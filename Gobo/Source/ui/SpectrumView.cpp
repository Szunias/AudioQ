#include "SpectrumView.h"
#include "../PluginProcessor.h"
#include "../dsp/BandLayout.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace
{
    constexpr float kMinHz = 20.0f;
    constexpr float kMaxHz = 20000.0f;
    const float     kLogSpan = std::log (kMaxHz / kMinHz);

    constexpr float kTopDb          = 0.0f;
    constexpr float kBottomDb       = -90.0f;
    constexpr float kGridStepDb     = 12.0f;
    constexpr float kRemovedRangeDb = 60.0f;     // right axis, drawn top-down
    constexpr float kNoCeilingDb    = 59.5f;     // the ceiling saturates at 60 dB: not limiting there

    // Focus band rules shared with the engine (GoboEngine::focusWindow)
    constexpr float kMinFocusRatio   = 1.26f;        // FOCUS_LOW <= FOCUS_HIGH / 1.26
    constexpr float kShoulderOctaves = 1.0f / 3.0f;  // raised-cosine shoulder outside each edge
    constexpr float kOpenLowHz       = 20.5f;        // at or below: no low limit
    constexpr float kOpenHighHz      = 19999.0f;     // at or above: no high limit

    // Per-frame smoothing in dB: quick to rise, calm to fall
    constexpr float kRiseCoeff          = 0.45f;
    constexpr float kFallCoeff          = 0.7f;
    constexpr float kSmoothFloorDb      = -120.0f;
    constexpr float kRepaintThresholdDb = 0.01f;

    // Layout at 1x
    constexpr int   kPlotLeft         = 38;
    constexpr int   kPlotRightMargin  = 32;
    constexpr int   kPlotTop          = 24;
    constexpr int   kPlotBottomMargin = 16;
    constexpr int   kHandleHitWidth   = 14;
    constexpr float kGripWidth        = 6.0f;
    constexpr float kGripHeight       = 16.0f;
    constexpr float kGripInset        = 4.0f;
    constexpr float kDotPitch         = 3.0f;

    using SpectrumArray = std::array<float, GoboTelemetry::kSpectrumPoints>;

    //==============================================================================
    juce::String glyph (juce::juce_wchar c) { return juce::String::charToString (c); }
    const juce::String& minusSign() { static const juce::String s = glyph (0x2212); return s; }
    const juce::String& separator() { static const juce::String s = " " + glyph (0x00b7) + " "; return s; }
    const juce::String& arrow()     { static const juce::String s = " " + glyph (0x2192) + " "; return s; }
    const juce::String& atLeast()   { static const juce::String s = glyph (0x2265) + " "; return s; }

    float finiteOr (float v, float fallback) noexcept { return std::isfinite (v) ? v : fallback; }

    /** Whole dB with a typographic minus: "−24". */
    juce::String formatDb (float db)
    {
        const int v = juce::roundToInt (db);
        return v < 0 ? minusSign() + juce::String (-v) : juce::String (v);
    }

    /** Level with the axis floor spelled out: "−42 dBFS", "< −90 dBFS". */
    juce::String formatLevel (float db)
    {
        return db <= kBottomDb ? "< " + formatDb (kBottomDb) + " dBFS" : formatDb (db) + " dBFS";
    }

    /** Three significant digits: 47.3 Hz, 180 Hz, 3.15 kHz, 12.4 kHz.
        fixed keeps trailing zeros so a value being dragged keeps a steady width. */
    juce::String formatHz (float hz, bool fixed = false)
    {
        juce::String number, unit (" Hz");

        if (hz >= 999.5f)
        {
            const float k = hz / 1000.0f;
            number = juce::String (k, k >= 9.995f ? 1 : 2);
            unit = " kHz";
        }
        else if (hz >= 99.95f)
        {
            number = juce::String (juce::roundToInt (hz));
        }
        else
        {
            number = juce::String (hz, 1);
        }

        if (! fixed && number.containsChar ('.'))
            number = number.trimCharactersAtEnd ("0").trimCharactersAtEnd (".");

        return number + unit;
    }

    /** Spectrum value at a frequency: point i covers 20 * 1000^(i/N) .. 20 * 1000^((i+1)/N) Hz. */
    float spectrumAt (const SpectrumArray& s, float hz) noexcept
    {
        const float t = std::log (juce::jlimit (kMinHz, kMaxHz, hz) / kMinHz) / kLogSpan;
        const int n = (int) s.size();
        return s[(size_t) juce::jlimit (0, n - 1, (int) (t * (float) n))];
    }

    /** Adds 1 x 1 px dots every kDotPitch px from a to b; phase carries the spacing across segments. */
    void addDots (juce::Path& p, juce::Point<float> a, juce::Point<float> b, float& phase)
    {
        const float length = a.getDistanceFrom (b);
        if (length <= 0.0f)
            return;

        const auto dir = (b - a) / length;
        float d = phase;
        for (; d <= length; d += kDotPitch)
        {
            const auto c = a + dir * d;
            p.addRectangle (c.x - 0.5f, c.y - 0.5f, 1.0f, 1.0f);
        }
        phase = d - length;
    }
}

//==============================================================================
/**
    Keyboard-focusable hit area for one focus edge. It draws nothing itself: the
    owner paints the handles above the plot layers. Drag (Shift/Ctrl/Cmd = fine),
    arrow keys (1/12 octave, Shift = 1/48), double-click resets the whole band.
*/
class SpectrumView::FocusHandle final : public juce::Component,
                                        public juce::SettableTooltipClient
{
public:
    FocusHandle (SpectrumView& ownerView, bool isHighEdge)
        : owner (ownerView), high (isHighEdge)
    {
        const juce::String name (high ? "Focus high" : "Focus low");
        setWantsKeyboardFocus (true);
        setMouseCursor (juce::MouseCursor::LeftRightResizeCursor);
        setTitle (name);
        setDescription (high ? "Upper edge of the focus band: GOBO learns and removes bleed only below this frequency."
                             : "Lower edge of the focus band: GOBO learns and removes bleed only above this frequency.");
        setTooltip (name + ": drag to limit where GOBO works (Shift for fine).\nDouble-click resets the band to 20 Hz - 20 kHz.");
    }

    ~FocusHandle() override
    {
        // never leave the host with an open automation gesture (editor closed mid-drag)
        finishGesture();
    }

    bool isHigh() const noexcept { return high; }
    bool isActive() const        { return isMouseOverOrDragging() || hasKeyboardFocus (false); }

    void mouseEnter (const juce::MouseEvent&) override { owner.repaint(); }
    void mouseExit (const juce::MouseEvent&) override  { owner.repaint(); }
    void focusGained (FocusChangeType) override        { owner.repaint(); }
    void focusLost (FocusChangeType) override          { owner.repaint(); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        lastX = e.getEventRelativeTo (&owner).position.x;
        dragX = owner.hzToX (owner.edgeHz (high));
        owner.repaint();
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        const float x = e.getEventRelativeTo (&owner).position.x;
        const bool fine = e.mods.isShiftDown() || e.mods.isCtrlDown() || e.mods.isCommandDown();
        dragX += (x - lastX) * (fine ? 0.1f : 1.0f);
        lastX = x;

        if (! inGesture)
        {
            owner.beginEdgeGesture (high);
            inGesture = true;
        }

        // Re-sync when the edge stopped at a limit, so reversing the drag moves it straight away
        const float appliedX = owner.hzToX (owner.setEdge (high, owner.xToHz (dragX)));
        if (std::abs (appliedX - dragX) > 0.5f)
            dragX = appliedX;
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        finishGesture();
        owner.repaint();
    }

    void mouseDoubleClick (const juce::MouseEvent&) override
    {
        finishGesture();
        owner.resetFocusBand();
    }

    bool keyPressed (const juce::KeyPress& key) override
    {
        const bool up   = key.isKeyCode (juce::KeyPress::rightKey) || key.isKeyCode (juce::KeyPress::upKey);
        const bool down = key.isKeyCode (juce::KeyPress::leftKey)  || key.isKeyCode (juce::KeyPress::downKey);
        if (! up && ! down)
            return false;

        const float octaves = key.getModifiers().isShiftDown() ? 1.0f / 48.0f : 1.0f / 12.0f;
        owner.setEdgeAsGesture (high, owner.edgeHz (high) * std::exp2 (up ? octaves : -octaves));
        return true;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        struct EdgeValue final : juce::AccessibilityValueInterface
        {
            explicit EdgeValue (FocusHandle& h) : handle (h) {}

            bool isReadOnly() const override                      { return false; }
            double getCurrentValue() const override               { return handle.owner.edgeHz (handle.high); }
            juce::String getCurrentValueAsString() const override { return formatHz (handle.owner.edgeHz (handle.high)); }
            void setValue (double v) override                     { handle.owner.setEdgeAsGesture (handle.high, (float) v); }
            AccessibleValueRange getRange() const override        { return { { kMinHz, kMaxHz }, 1.0 }; }

            void setValueAsString (const juce::String& text) override
            {
                auto& p = handle.owner.edgeParam (handle.high);
                setValue (p.convertFrom0to1 (p.getValueForText (text)));
            }

            FocusHandle& handle;
        };

        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::slider,
                                                             juce::AccessibilityActions(),
                                                             juce::AccessibilityHandler::Interfaces { std::make_unique<EdgeValue> (*this) });
    }

private:
    void finishGesture()
    {
        if (inGesture)
        {
            owner.endEdgeGesture (high);
            inGesture = false;
        }
    }

    SpectrumView& owner;
    const bool high;
    float lastX = 0.0f, dragX = 0.0f;
    bool inGesture = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (FocusHandle)
};

//==============================================================================
SpectrumView::SpectrumView (juce::AudioProcessorValueTreeState& apvts)
    : undoManager (apvts.undoManager),
      lowParam  (dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (ids::focusLow))),
      highParam (dynamic_cast<juce::RangedAudioParameter*> (apvts.getParameter (ids::focusHigh)))
{
    jassert (lowParam != nullptr && highParam != nullptr);

    setTitle ("Spectrum");
    setDescription ("Input, modelled bleed and output spectra with the dB removed per band. "
                    "The two focus handles limit where GOBO learns and removes bleed.");

    micS.fill (kSmoothFloorDb);
    modelS.fill (kSmoothFloorDb);
    outS.fill (kSmoothFloorDb);

    lowHandle  = std::make_unique<FocusHandle> (*this, false);
    highHandle = std::make_unique<FocusHandle> (*this, true);
    addAndMakeVisible (*lowHandle);
    addAndMakeVisible (*highHandle);

    // ParameterAttachment delivers host / automation changes on the message thread
    lowAttachment  = std::make_unique<juce::ParameterAttachment> (*lowParam,  [this] (float hz) { focusParameterChanged (false, hz); });
    highAttachment = std::make_unique<juce::ParameterAttachment> (*highParam, [this] (float hz) { focusParameterChanged (true, hz); });
    lowAttachment->sendInitialUpdate();
    highAttachment->sendInitialUpdate();
}

SpectrumView::~SpectrumView() = default;

std::unique_ptr<juce::AccessibilityHandler> SpectrumView::createAccessibilityHandler()
{
    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::group);
}

//==============================================================================
// Geometry

float SpectrumView::hzToX (float hz) const noexcept
{
    const float t = std::log (juce::jlimit (kMinHz, kMaxHz, hz) / kMinHz) / kLogSpan;
    return plot.getX() + t * plot.getWidth();
}

float SpectrumView::xToHz (float x) const noexcept
{
    const float t = plot.getWidth() > 0.0f ? juce::jlimit (0.0f, 1.0f, (x - plot.getX()) / plot.getWidth()) : 0.0f;
    return t >= 1.0f ? kMaxHz : kMinHz * std::exp (t * kLogSpan);
}

float SpectrumView::dbToY (float db) const noexcept
{
    // Values off the axis land just beyond the plot edge, where the clip hides them
    const float d = juce::jlimit (kBottomDb - 4.0f, kTopDb + 2.0f, db);
    return plot.getY() + (kTopDb - d) / (kTopDb - kBottomDb) * plot.getHeight();
}

float SpectrumView::removedToY (float db) const noexcept
{
    return plot.getY() + juce::jlimit (0.0f, kRemovedRangeDb, db) / kRemovedRangeDb * plot.getHeight();
}

int SpectrumView::bandAt (float hz) const noexcept
{
    // Nearest centre on the ERB-rate scale, i.e. the band whose drawn strip contains hz
    const double e = BandLayout::hzToErbRate (hz);
    int best = -1;
    double bestDistance = 0.0;

    for (int b = 0; b < latest.numBands; ++b)
    {
        const double d = std::abs (BandLayout::hzToErbRate (latest.bandHz[(size_t) b]) - e);
        if (best < 0 || d < bestDistance)
        {
            best = b;
            bestDistance = d;
        }
    }
    return best;
}

//==============================================================================
// Focus band

juce::RangedAudioParameter& SpectrumView::edgeParam (bool high) const noexcept
{
    return high ? *highParam : *lowParam;
}

float SpectrumView::setEdge (bool high, float hz)
{
    // Keep FOCUS_LOW <= FOCUS_HIGH / 1.26 whichever edge moves
    const float limited = high
        ? juce::jlimit (juce::jmin (kMaxHz, juce::jmax (kMinHz, focusLowHz) * kMinFocusRatio), kMaxHz, hz)
        : juce::jlimit (kMinHz, juce::jmax (kMinHz, juce::jmin (kMaxHz, focusHighHz) / kMinFocusRatio), hz);

    auto& p = edgeParam (high);
    p.setValueNotifyingHost (p.convertTo0to1 (limited));
    return limited;
}

void SpectrumView::beginEdgeGesture (bool high)
{
    if (undoManager != nullptr)
        undoManager->beginNewTransaction();

    edgeParam (high).beginChangeGesture();
}

void SpectrumView::endEdgeGesture (bool high)
{
    edgeParam (high).endChangeGesture();
}

void SpectrumView::setEdgeAsGesture (bool high, float hz)
{
    beginEdgeGesture (high);
    setEdge (high, hz);
    endEdgeGesture (high);
}

void SpectrumView::resetFocusBand()
{
    if (undoManager != nullptr)
        undoManager->beginNewTransaction();

    const auto reset = [] (juce::RangedAudioParameter& p, float hz)
    {
        p.beginChangeGesture();
        p.setValueNotifyingHost (p.convertTo0to1 (hz));
        p.endChangeGesture();
    };

    reset (*lowParam, kMinHz);
    reset (*highParam, kMaxHz);
}

void SpectrumView::focusParameterChanged (bool high, float hz)
{
    (high ? focusHighHz : focusLowHz) = juce::jlimit (kMinHz, kMaxHz, finiteOr (hz, high ? kMaxHz : kMinHz));
    updateHandleBounds();

    if (auto* handler = (high ? highHandle : lowHandle)->getAccessibilityHandler())
        handler->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);

    repaint();
}

void SpectrumView::updateHandleBounds()
{
    if (plotArea.isEmpty())
        return;

    for (auto* handle : { lowHandle.get(), highHandle.get() })
    {
        const int x = juce::roundToInt (hzToX (edgeHz (handle->isHigh())));
        handle->setBounds (x - kHandleHitWidth / 2, plotArea.getY(), kHandleHitWidth, plotArea.getHeight());
    }
}

//==============================================================================
// Telemetry

void SpectrumView::setTelemetry (const GoboTelemetry& t)
{
    if (hasTelemetry && t.frameCounter == latest.frameCounter)
        return;

    float maxDelta = 0.0f;
    const auto smooth = [&maxDelta] (Spectrum& s, const Spectrum& in)
    {
        for (size_t i = 0; i < s.size(); ++i)
        {
            const float x = juce::jlimit (kSmoothFloorDb, 12.0f, finiteOr (in[i], kSmoothFloorDb));
            const float c = x > s[i] ? kRiseCoeff : kFallCoeff;
            const float y = c * s[i] + (1.0f - c) * x;
            maxDelta = juce::jmax (maxDelta, std::abs (y - s[i]));
            s[i] = y;
        }
    };

    smooth (micS, t.micDb);
    smooth (modelS, t.modelDb);
    smooth (outS, t.outDb);
    peakMicDb = *std::max_element (micS.begin(), micS.end());

    const int nb = juce::jlimit (0, GoboTelemetry::kMaxBands, t.numBands);
    const auto differs = [nb] (const auto& a, const auto& b)
    {
        return std::memcmp (a.data(), b.data(), sizeof (a[0]) * (size_t) nb) != 0;
    };

    const bool bandsChanged = ! hasTelemetry
                           || nb != latest.numBands
                           || t.state != latest.state
                           || t.refActive != latest.refActive
                           || differs (t.bandHz, latest.bandHz)
                           || differs (t.removedDb, latest.removedDb)
                           || differs (t.ceilingDb, latest.ceilingDb)
                           || differs (t.inFocus, latest.inFocus)
                           || differs (t.localDominant, latest.localDominant)
                           || (hovering && (differs (t.bleedDb, latest.bleedDb) || differs (t.residualGainDb, latest.residualGainDb)));

    latest = t;
    latest.numBands = nb;
    for (size_t b = 0; b < (size_t) nb; ++b)
    {
        latest.bandHz[b]         = juce::jlimit (1.0f, 96000.0f, finiteOr (t.bandHz[b], kMinHz));
        latest.bleedDb[b]        = finiteOr (t.bleedDb[b], kSmoothFloorDb);
        latest.removedDb[b]      = juce::jlimit (0.0f, 80.0f, finiteOr (t.removedDb[b], 0.0f));
        latest.ceilingDb[b]      = juce::jlimit (0.0f, kRemovedRangeDb, finiteOr (t.ceilingDb[b], kRemovedRangeDb));
        latest.residualGainDb[b] = juce::jlimit (-80.0f, 0.0f, finiteOr (t.residualGainDb[b], 0.0f));
    }
    hasTelemetry = true;

    if (maxDelta < kRepaintThresholdDb && ! bandsChanged)
        return;

    rebuildDataPaths();

    if (hovering)
        updateHoverInfo();

    repaint();
}

//==============================================================================
// Layout and static layer

void SpectrumView::resized()
{
    const auto r = getLocalBounds();
    plotArea = juce::Rectangle<int>::leftTopRightBottom (kPlotLeft, kPlotTop,
                                                         juce::jmax (kPlotLeft + 1, r.getRight() - kPlotRightMargin),
                                                         juce::jmax (kPlotTop + 1, r.getBottom() - kPlotBottomMargin));
    plot = plotArea.toFloat();

    background = juce::Image();
    hovering = false;
    hoverBand = -1;

    updateHandleBounds();
    rebuildDataPaths();
}

void SpectrumView::rebuildBackground (float scale)
{
    const int w = juce::jmax (1, juce::roundToInt ((float) getWidth() * scale));
    const int h = juce::jmax (1, juce::roundToInt ((float) getHeight() * scale));

    background = juce::Image (juce::Image::ARGB, w, h, true);
    backgroundScale = scale;

    juce::Graphics g (background);
    g.addTransform (juce::AffineTransform::scale ((float) w / (float) getWidth(), (float) h / (float) getHeight()));
    renderBackground (g, scale);
}

void SpectrumView::renderBackground (juce::Graphics& g, float scale) const
{
    // Hairlines snap to whole physical pixels so the grid stays crisp at any UI scale
    const auto snap = [scale] (float v) { return std::round (v * scale) / scale; };
    const float px = juce::jmax (1.0f, std::round (scale)) / scale;

    theme::drawPanel (g, getLocalBounds().toFloat());
    theme::drawSectionLabel (g, "Spectrum", { 12, 4, 160, 16 });
    drawLegend (g);

    g.setColour (theme::plotBg);
    g.fillRect (plot);

    // Frequency grid: faint lines at 2..9 x each decade, labelled lines brighter, decades brightest
    for (float decade = 10.0f; decade < kMaxHz; decade *= 10.0f)
    {
        for (int m = 1; m <= 9; ++m)
        {
            const float hz = decade * (float) m;
            if (hz <= kMinHz || hz >= kMaxHz)
                continue;

            g.setColour (m == 1 ? theme::hairline : (m == 2 || m == 5) ? theme::grid : theme::grid.withAlpha (0.5f));
            g.fillRect (juce::Rectangle<float> (snap (hzToX (hz)), plot.getY(), px, plot.getHeight()));
        }
    }

    // Level grid, 12 dB
    g.setColour (theme::grid);
    for (float db = kTopDb - kGridStepDb; db > kBottomDb; db -= kGridStepDb)
        g.fillRect (juce::Rectangle<float> (plot.getX(), snap (dbToY (db)), plot.getWidth(), px));

    g.setColour (theme::hairline);
    g.drawRect (plot.expanded (px), px);

    g.setFont (theme::mono (9.5f));

    // Left axis (dBFS), unit in the bottom-left corner
    g.setColour (theme::textDim);
    for (float db = kTopDb; db > kBottomDb; db -= 2.0f * kGridStepDb)
        g.drawText (formatDb (db), juce::Rectangle<float> (0.0f, dbToY (db) - 6.0f, plot.getX() - 5.0f, 12.0f),
                    juce::Justification::centredRight, false);

    // Frequency axis, unit at its right end
    struct Tick { float hz; const char* label; };
    static constexpr Tick ticks[] = { { 50.0f, "50" },     { 100.0f, "100" },  { 200.0f, "200" },  { 500.0f, "500" },
                                      { 1000.0f, "1k" },   { 2000.0f, "2k" },  { 5000.0f, "5k" },  { 10000.0f, "10k" } };
    const float labelY = plot.getBottom() + 2.0f;
    for (const auto& tick : ticks)
        g.drawText (tick.label, juce::Rectangle<float> (hzToX (tick.hz) - 20.0f, labelY, 40.0f, 12.0f),
                    juce::Justification::centred, false);

    g.setColour (theme::textFaint);
    g.drawText ("Hz", juce::Rectangle<float> (plot.getRight() - 30.0f, labelY, 30.0f, 12.0f), juce::Justification::centredRight, false);
    g.drawText ("dBFS", juce::Rectangle<float> (0.0f, labelY, plot.getX() - 5.0f, 12.0f), juce::Justification::centredRight, false);

    // Right axis: dB removed, 0 at the top; amber because it belongs to the removed curve
    g.setColour (theme::amber.withAlpha (0.4f));
    for (float db = 0.0f; db <= kRemovedRangeDb; db += 10.0f)
        g.fillRect (juce::Rectangle<float> (plot.getRight() + px, snap (removedToY (db)), 3.0f, px));

    g.setColour (theme::amber.withAlpha (0.7f));
    for (float db = 0.0f; db < kRemovedRangeDb; db += 20.0f)
        g.drawText (formatDb (db), juce::Rectangle<float> (plot.getRight() + 6.0f, removedToY (db) - 6.0f, 28.0f, 12.0f),
                    juce::Justification::centredLeft, false);

    g.setColour (theme::amber.withAlpha (0.5f));
    g.drawText ("dB", juce::Rectangle<float> (plot.getRight() + 6.0f, 4.0f, 28.0f, 16.0f), juce::Justification::centredLeft, false);
}

void SpectrumView::drawLegend (juce::Graphics& g) const
{
    enum class Swatch { line, fill, thickLine, steps, dots };
    struct Item { const char* label; Swatch swatch; juce::Colour colour; };

    // Left-axis series, then (after a hairline) the right-axis ones
    const Item items[] = { { "Input",          Swatch::line,      theme::micLine },
                           { "Bleed model",    Swatch::fill,      theme::amber },
                           { "Output",         Swatch::thickLine, theme::cyan },
                           { "Removed",        Swatch::steps,     theme::amber },
                           { "Linear ceiling", Swatch::dots,      theme::textDim } };
    constexpr size_t firstRightAxisItem = 3;
    constexpr float swatchWidth = 12.0f, swatchGap = 5.0f, itemGap = 12.0f, groupGap = 10.0f;
    constexpr float centreY = 12.0f;

    const auto font = theme::ui (10.5f);
    float total = 2.0f * groupGap + 1.0f + itemGap * (float) (std::size (items) - 2);
    for (const auto& item : items)
        total += swatchWidth + swatchGap + juce::GlyphArrangement::getStringWidth (font, item.label);

    float x = plot.getRight() - 14.0f - total;
    g.setFont (font);

    for (size_t i = 0; i < std::size (items); ++i)
    {
        const auto& item = items[i];

        if (i == firstRightAxisItem)
        {
            x += groupGap;
            g.setColour (theme::hairline);
            g.fillRect (juce::Rectangle<float> (x, centreY - 5.0f, 1.0f, 10.0f));
            x += 1.0f + groupGap;
        }
        else if (i > 0)
        {
            x += itemGap;
        }

        g.setColour (item.colour);
        switch (item.swatch)
        {
            case Swatch::line:
                g.fillRect (juce::Rectangle<float> (x, centreY - 0.5f, swatchWidth, 1.0f));
                break;
            case Swatch::thickLine:
                g.fillRect (juce::Rectangle<float> (x, centreY - 0.75f, swatchWidth, 1.5f));
                break;
            case Swatch::fill:
                g.setColour (item.colour.withAlpha (0.35f));
                g.fillRect (juce::Rectangle<float> (x + 1.0f, centreY - 3.5f, swatchWidth - 2.0f, 7.0f));
                g.setColour (item.colour.withAlpha (0.6f));
                g.fillRect (juce::Rectangle<float> (x + 1.0f, centreY - 3.5f, swatchWidth - 2.0f, 1.0f));
                break;
            case Swatch::steps:
            {
                juce::Path step;
                step.startNewSubPath (x, centreY - 3.0f);
                step.lineTo (x + 5.0f, centreY - 3.0f);
                step.lineTo (x + 5.0f, centreY + 2.0f);
                step.lineTo (x + swatchWidth, centreY + 2.0f);
                g.setColour (item.colour.withAlpha (0.9f));
                g.strokePath (step, juce::PathStrokeType (1.25f, juce::PathStrokeType::mitered, juce::PathStrokeType::butt));
                break;
            }
            case Swatch::dots:
                for (int d = 0; d < 4; ++d)
                    g.fillRect (juce::Rectangle<float> (x + 0.5f + kDotPitch * (float) d, centreY - 0.5f, 1.0f, 1.0f));
                break;
        }

        x += swatchWidth + swatchGap;
        const float textWidth = juce::GlyphArrangement::getStringWidth (font, item.label);
        g.setColour (theme::textDim);
        g.drawText (item.label, juce::Rectangle<float> (x, centreY - 7.0f, textWidth + 2.0f, 14.0f),
                    juce::Justification::centredLeft, false);
        x += textWidth;
    }
}

//==============================================================================
// Data layers

void SpectrumView::buildSpectrumPath (juce::Path& p, const Spectrum& s, bool closeToBottom) const
{
    p.clear();

    const float step   = plot.getWidth() / (float) s.size();
    const float left   = plot.getX() - 1.0f;
    const float right  = plot.getRight() + 1.0f;
    const float bottom = plot.getBottom() + 6.0f;

    if (closeToBottom)
    {
        p.startNewSubPath (left, bottom);
        p.lineTo (left, dbToY (s.front()));
    }
    else
    {
        p.startNewSubPath (left, dbToY (s.front()));
    }

    for (size_t i = 0; i < s.size(); ++i)
        p.lineTo (plot.getX() + step * ((float) i + 0.5f), dbToY (s[i]));

    p.lineTo (right, dbToY (s.back()));

    if (closeToBottom)
    {
        p.lineTo (right, bottom);
        p.closeSubPath();
    }
}

void SpectrumView::rebuildDataPaths()
{
    for (auto* p : { &micStroke, &outStroke, &modelFill, &modelEdge, &removedStroke, &ceilingDots })
        p->clear();

    if (plot.isEmpty() || ! hasTelemetry)
        return;

    // Strokes are flattened here (not in paint) so painting only fills prebuilt outlines
    const juce::PathStrokeType thin (1.0f, juce::PathStrokeType::beveled, juce::PathStrokeType::butt);
    const juce::PathStrokeType wide (1.5f, juce::PathStrokeType::beveled, juce::PathStrokeType::butt);

    buildSpectrumPath (modelFill, modelS, true);
    buildSpectrumPath (scratch, modelS, false);
    thin.createStrokedPath (modelEdge, scratch);
    buildSpectrumPath (scratch, micS, false);
    thin.createStrokedPath (micStroke, scratch);
    buildSpectrumPath (scratch, outS, false);
    wide.createStrokedPath (outStroke, scratch);

    const int nb = latest.numBands;
    if (nb <= 0)
        return;

    // Band edges halfway between neighbouring centres on the ERB-rate scale
    const auto erb = [this] (int b) { return BandLayout::hzToErbRate (latest.bandHz[(size_t) b]); };
    const double firstHalf = nb > 1 ? 0.5 * (erb (1) - erb (0)) : 0.5;
    const double lastHalf  = nb > 1 ? 0.5 * (erb (nb - 1) - erb (nb - 2)) : 0.5;
    for (int b = 0; b <= nb; ++b)
    {
        const double e = b == 0  ? erb (0) - firstHalf
                       : b == nb ? erb (nb - 1) + lastHalf
                                 : 0.5 * (erb (b - 1) + erb (b));
        bandEdgeX[(size_t) b] = hzToX ((float) BandLayout::erbRateToHz (e));
    }

    // Removed per band: stepped line hanging from the top (right axis). Bands outside the
    // focus band are not processed at all, so they are left out rather than drawn as 0 dB.
    scratch.clear();
    bool inRun = false;
    for (size_t b = 0; b < (size_t) nb; ++b)
    {
        if (latest.inFocus[b] == 0)
        {
            inRun = false;
            continue;
        }

        const float y = removedToY (latest.removedDb[b]);
        if (inRun)
            scratch.lineTo (bandEdgeX[b], y);
        else
            scratch.startNewSubPath (bandEdgeX[b], y);
        scratch.lineTo (bandEdgeX[b + 1], y);
        inRun = true;
    }
    juce::PathStrokeType (1.25f, juce::PathStrokeType::mitered, juce::PathStrokeType::butt).createStrokedPath (removedStroke, scratch);

    // Linear ceiling: dotted steps, only in focus and where it actually limits (below 60 dB)
    float phase = 0.0f;
    bool open = false;
    juce::Point<float> pen;
    for (size_t b = 0; b < (size_t) nb; ++b)
    {
        if (latest.inFocus[b] == 0 || latest.ceilingDb[b] >= kNoCeilingDb)
        {
            open = false;
            continue;
        }

        const float y = removedToY (latest.ceilingDb[b]);
        const juce::Point<float> start (bandEdgeX[b], y), end (bandEdgeX[b + 1], y);

        if (open)
            addDots (ceilingDots, pen, start, phase);
        else
            phase = 0.0f;

        addDots (ceilingDots, start, end, phase);
        pen = end;
        open = true;
    }
}

//==============================================================================
// Hover

void SpectrumView::mouseMove (const juce::MouseEvent& e)  { setHover (e.position); }
void SpectrumView::mouseDrag (const juce::MouseEvent& e)  { setHover (e.position); }

void SpectrumView::mouseExit (const juce::MouseEvent&)
{
    if (! hovering)
        return;

    hovering = false;
    hoverBand = -1;
    repaint();
}

void SpectrumView::setHover (juce::Point<float> pos)
{
    const bool inside = plot.contains (pos);
    if (! inside && ! hovering)
        return;

    hovering = inside;
    hoverPos = pos;

    if (hovering)
        updateHoverInfo();
    else
        hoverBand = -1;

    repaint();
}

void SpectrumView::updateHoverInfo()
{
    const float hz = xToHz (hoverPos.x);
    hoverBand = bandAt (hz);

    juce::AttributedString text;
    juce::String plain;
    const auto wordFont = theme::ui (11.0f);
    const auto numberFont = theme::mono (11.0f);
    juce::Colour colour = theme::text;

    const auto words   = [&] (const juce::String& s) { text.append (s, wordFont, colour);   plain << s; };
    const auto numbers = [&] (const juce::String& s) { text.append (s, numberFont, colour); plain << s; };
    // "value unit": the value in the tabular face, the unit in the UI face
    const auto quantity = [&] (const juce::String& s)
    {
        numbers (s.upToLastOccurrenceOf (" ", false, false));
        words (s.fromLastOccurrenceOf (" ", true, false));
    };
    const auto newLine = [&] { words ("\n"); colour = theme::textDim; };
    const auto levels  = [&] (float atHz)
    {
        words ("input ");
        quantity (formatLevel (spectrumAt (micS, atHz)));
        words (separator() + "output ");
        quantity (formatLevel (spectrumAt (outS, atHz)));
    };

    if (hoverBand < 0)
    {
        quantity (formatHz (hz));
        if (hasTelemetry)
        {
            words (separator());
            levels (hz);
        }
    }
    else
    {
        const auto b = (size_t) hoverBand;
        const float bandHz = latest.bandHz[b];
        const float bleed = latest.bleedDb[b];
        const float removed = latest.removedDb[b];

        const auto bleedPath = [&]
        {
            words ("bleed ");
            numbers (formatDb (bleed));
            words (arrow());
            quantity (formatDb (bleed - removed) + " dB");
            words (separator() + "removed ");
            quantity (formatDb (removed) + " dB");
        };

        quantity (formatHz (bandHz));

        if (latest.state == GoboTelemetry::State::noReference)
        {
            words (separator() + "no reference: nothing to cancel");
            newLine();
            levels (bandHz);
        }
        else if (latest.inFocus[b] == 0)
        {
            words (separator() + "outside focus band");
            newLine();
            words ("left untouched: not learned, not subtracted");
        }
        else if (! latest.refActive)
        {
            words (separator() + "reference silent: nothing to remove");
            newLine();
            levels (bandHz);
        }
        else if (latest.localDominant[b] != 0)
        {
            words (separator() + "local source dominant: adaptation paused");
            newLine();
            bleedPath();
        }
        else if (bleed <= kBottomDb)
        {
            words (separator() + "no measurable bleed");
            newLine();
            levels (bandHz);
        }
        else
        {
            words (separator());
            bleedPath();
            newLine();

            // Split the removal into the linear stage and the residual stage (its gain is <= 0 dB)
            const float residual = juce::jlimit (0.0f, removed, -latest.residualGainDb[b]);
            const float linear = removed - residual;
            const float ceiling = latest.ceilingDb[b];

            words ("linear ");
            quantity (formatDb (linear) + " dB");
            words (" + residual ");
            quantity (formatDb (residual) + " dB");

            if (ceiling >= kNoCeilingDb)
            {
                words (separator() + "linear ceiling " + atLeast());
                quantity (formatDb (kRemovedRangeDb) + " dB");
            }
            else if (linear >= ceiling - 1.5f)
            {
                words (separator() + "linear ceiling reached (low coherence)");
            }
            else
            {
                words (separator() + "linear ceiling ");
                quantity (formatDb (ceiling) + " dB");
            }
        }
    }

    if (plain == infoPlain)
        return;

    infoPlain = plain;
    text.setWordWrap (juce::AttributedString::none);
    text.setLineSpacing (2.0f);
    infoLayout.createLayout (text, 1000.0f);
}

//==============================================================================
// Painting

void SpectrumView::paint (juce::Graphics& g)
{
    if (getWidth() <= 0 || getHeight() <= 0)
        return;

    // The editor scales the whole UI with a transform: render the static layer at the physical scale
    const float scale = juce::jlimit (0.5f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (background.isNull() || ! juce::approximatelyEqual (scale, backgroundScale))
        rebuildBackground (scale);

    g.drawImageTransformed (background, juce::AffineTransform::scale ((float) getWidth()  / (float) background.getWidth(),
                                                                      (float) getHeight() / (float) background.getHeight()));

    {
        juce::Graphics::ScopedSaveState state (g);
        g.reduceClipRegion (plotArea);

        if (hovering && hoverBand >= 0)
        {
            const auto b = (size_t) hoverBand;
            g.setColour (theme::text.withAlpha (0.04f));
            g.fillRect (juce::Rectangle<float>::leftTopRightBottom (bandEdgeX[b], plot.getY(), bandEdgeX[b + 1], plot.getBottom()));
        }

        // 35 % at the top of the plot, fading towards the floor so a broad model reads calmly
        g.setGradientFill (juce::ColourGradient::vertical (theme::amber.withAlpha (0.35f), plot.getY(),
                                                           theme::amber.withAlpha (0.12f), plot.getBottom()));
        g.fillPath (modelFill);
        g.setColour (theme::amber.withAlpha (0.6f));
        g.fillPath (modelEdge);
        g.setColour (theme::micLine);
        g.fillPath (micStroke);
        g.setColour (theme::cyan);
        g.fillPath (outStroke);
        g.setColour (theme::textDim);
        g.fillPath (ceilingDots);

        // Removed per band: full strength while the reference plays, dimmed while it is held
        g.setColour (theme::amber.withAlpha (latest.refActive ? 0.9f : 0.45f));
        g.fillPath (removedStroke);

        drawFocusDim (g);

        if (hovering)
        {
            g.setColour (theme::text.withAlpha (0.22f));
            g.fillRect (juce::Rectangle<float> (std::floor (hoverPos.x), plot.getY(), 1.0f, plot.getHeight()));
            g.fillRect (juce::Rectangle<float> (plot.getX(), std::floor (hoverPos.y), plot.getWidth(), 1.0f));
        }
    }

    drawFocusHandle (g, *lowHandle);
    drawFocusHandle (g, *highHandle);

    if (peakMicDb <= kBottomDb)
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::ui (11.0f));
        g.drawText ("No input signal", plotArea, juce::Justification::centred, false);
    }

    if (hovering && infoPlain.isNotEmpty())
        drawInfoBox (g);
}

void SpectrumView::drawFocusDim (juce::Graphics& g) const
{
    // Effective edges, read exactly as the engine reads them
    const float lo = juce::jmin (focusLowHz, focusHighHz / kMinFocusRatio);
    const float hi = juce::jmax (focusLowHz * kMinFocusRatio, focusHighHz);
    const float shoulder = std::exp2 (kShoulderOctaves);
    const auto dim = theme::focusDim;

    const auto shade = [&] (float edgeX, float outerX)
    {
        // Raised-cosine shoulder: no dimming at the edge, full dimming 1/3 octave outside it
        juce::ColourGradient ramp (dim.withAlpha (0.0f), edgeX, 0.0f, dim, outerX, 0.0f, false);
        ramp.addColour (0.25, dim.withMultipliedAlpha (0.146f));
        ramp.addColour (0.50, dim.withMultipliedAlpha (0.5f));
        ramp.addColour (0.75, dim.withMultipliedAlpha (0.854f));
        g.setGradientFill (ramp);
        g.fillRect (juce::Rectangle<float>::leftTopRightBottom (juce::jmin (edgeX, outerX), plot.getY(),
                                                                juce::jmax (edgeX, outerX), plot.getBottom()));

        g.setColour (dim);
        if (outerX < edgeX)
            g.fillRect (juce::Rectangle<float>::leftTopRightBottom (plot.getX(), plot.getY(), outerX, plot.getBottom()));
        else
            g.fillRect (juce::Rectangle<float>::leftTopRightBottom (outerX, plot.getY(), plot.getRight(), plot.getBottom()));
    };

    if (lo > kOpenLowHz)
        shade (hzToX (lo), hzToX (lo / shoulder));

    if (hi < kOpenHighHz)
        shade (hzToX (hi), hzToX (hi * shoulder));
}

void SpectrumView::drawFocusHandle (juce::Graphics& g, const FocusHandle& handle) const
{
    const bool high = handle.isHigh();
    const float hz = edgeHz (high);
    const bool active = handle.isActive();
    const bool unlimited = high ? hz >= kOpenHighHz : hz <= kOpenLowHz;
    const float x = juce::jlimit (plot.getX(), plot.getRight() - 1.0f, std::floor (hzToX (hz)));

    g.setColour (active ? theme::text.withAlpha (0.85f) : theme::textDim.withAlpha (unlimited ? 0.35f : 0.7f));
    g.fillRect (juce::Rectangle<float> (x, plot.getY(), 1.0f, plot.getHeight()));

    // Grip tab on the inner side of the edge, like a bracket around the band
    const juce::Rectangle<float> grip (high ? x - kGripWidth : x + 1.0f, plot.getY() + kGripInset, kGripWidth, kGripHeight);
    g.setColour (handle.isMouseButtonDown() ? theme::text : active ? theme::textDim : theme::lineStrong);
    g.fillRoundedRectangle (grip, 1.5f);
    g.setColour (theme::plotBg.withAlpha (0.7f));
    for (const float ridge : { 2.0f, 4.0f })
        g.fillRect (juce::Rectangle<float> (grip.getX() + ridge, grip.getY() + 4.0f, 1.0f, grip.getHeight() - 8.0f));

    if (handle.hasKeyboardFocus (false))
    {
        g.setColour (theme::amber.withAlpha (0.7f));
        g.drawRoundedRectangle (grip.expanded (1.5f), 2.5f, 1.0f);
    }

    if (! active)
        return;

    // Value chip beside the grip, inside the band unless there is no room there
    const auto value = formatHz (hz, true);
    const auto number = value.upToLastOccurrenceOf (" ", false, false);
    const auto unit = value.fromLastOccurrenceOf (" ", true, false);
    const auto numberFont = theme::mono (11.0f);
    const auto unitFont = theme::ui (11.0f);
    const float numberWidth = juce::GlyphArrangement::getStringWidth (numberFont, number);
    const float unitWidth = juce::GlyphArrangement::getStringWidth (unitFont, unit);
    const float w = std::ceil (numberWidth + unitWidth) + 10.0f;
    const float inside  = high ? grip.getX() - 4.0f - w : grip.getRight() + 4.0f;
    const float outside = high ? grip.getRight() + 4.0f : grip.getX() - 4.0f - w;
    const bool fitsInside = inside >= plot.getX() + 2.0f && inside + w <= plot.getRight() - 2.0f;
    const float chipX = juce::jlimit (plot.getX() + 2.0f, juce::jmax (plot.getX() + 2.0f, plot.getRight() - 2.0f - w),
                                      fitsInside ? inside : outside);
    const juce::Rectangle<float> chip (chipX, grip.getY(), w, 16.0f);

    g.setColour (theme::raised);
    g.fillRoundedRectangle (chip, 3.0f);
    g.setColour (theme::lineStrong);
    g.drawRoundedRectangle (chip.reduced (0.5f), 3.0f, 1.0f);
    g.setColour (theme::text);
    g.setFont (numberFont);
    g.drawText (number, chip.withTrimmedLeft (5.0f).withWidth (numberWidth + 1.0f), juce::Justification::centredLeft, false);
    g.setFont (unitFont);
    g.drawText (unit, chip.withTrimmedLeft (5.0f + numberWidth).withWidth (unitWidth + 1.0f), juce::Justification::centredLeft, false);
}

void SpectrumView::drawInfoBox (juce::Graphics& g) const
{
    const float w = std::ceil (infoLayout.getWidth()) + 16.0f;
    const float h = std::ceil (infoLayout.getHeight()) + 10.0f;
    const auto area = plot.reduced (3.0f);

    // Beside the cursor, flipped away from the right edge and from the lower half
    float x = hoverPos.x + 14.0f;
    if (x + w > area.getRight())
        x = hoverPos.x - 14.0f - w;
    float y = hoverPos.y > plot.getCentreY() ? hoverPos.y - 12.0f - h : hoverPos.y + 12.0f;

    x = juce::jlimit (area.getX(), juce::jmax (area.getX(), area.getRight() - w), x);
    y = juce::jlimit (area.getY(), juce::jmax (area.getY(), area.getBottom() - h), y);
    const juce::Rectangle<float> box (x, y, w, h);

    g.setColour (theme::raised.withAlpha (0.96f));
    g.fillRoundedRectangle (box, 4.0f);
    g.setColour (theme::lineStrong);
    g.drawRoundedRectangle (box.reduced (0.5f), 4.0f, 1.0f);
    infoLayout.draw (g, box.reduced (8.0f, 5.0f));
}
