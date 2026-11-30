#include "TimelineView.h"
#include "Theme.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    using State = GoboTelemetry::State;

    constexpr int    kNumStates    = 7;
    constexpr double kHopsPerFrame = 2.0;           // the engine publishes telemetry every 2 hops

    constexpr float kBleedFloorDb   = -80.0f;       // amber intensity spans -80 .. -20 dBFS
    constexpr float kBleedTopDb     = -20.0f;
    constexpr float kLeakDb         = -60.0f;       // output residual above this is "still leaking"
    constexpr float kLeakReleaseDbPerSec = 40.0f;   // joins transient leaks into readable regions
    constexpr float kRampGamma      = 1.2f;         // keeps the bleed noise floor calm
    constexpr float kSilentDb       = -200.0f;      // stored for silence and invalid input
    constexpr float kMaxDb          = 40.0f;
    constexpr float kReadoutFloorDb = -90.0f;       // the readout says "< −90" below this

    // Layout at 1x (640 x 74): info column | band axis | plot, with the state lane under the plot
    constexpr int   kPadX = 12, kInfoW = 64, kAxisW = 36, kAxisGap = 4;
    constexpr int   kTop = 4, kLaneGap = 3, kLaneH = 6, kBottom = 4;
    constexpr float kLegendBleedY = 28.0f, kLegendLeakY = 41.0f;   // legend row centres
    constexpr float kSwatchW = 14.0f, kSwatchH = 7.0f;
    constexpr float kChipH = 16.0f;

    //==============================================================================
    juce::String glyph (juce::juce_wchar c) { return juce::String::charToString (c); }
    const juce::String& minusSign() { static const juce::String s = glyph (0x2212); return s; }
    const juce::String& separator() { static const juce::String s = " " + glyph (0x00b7) + " "; return s; }
    const juce::String& arrow()     { static const juce::String s = " " + glyph (0x2192) + " "; return s; }

    float sanitiseDb (float v) noexcept
    {
        return std::isfinite (v) ? juce::jlimit (kSilentDb, kMaxDb, v) : kSilentDb;
    }

    /** Whole dB with a typographic minus: "−34". */
    juce::String formatDb (float db)
    {
        const int v = juce::roundToInt (db);
        return v < 0 ? minusSign() + juce::String (-v) : juce::String (v);
    }

    /** "−34", or "< −90" below the readout floor. */
    juce::String formatLevel (float db)
    {
        return db <= kReadoutFloorDb ? "< " + formatDb (kReadoutFloorDb) : formatDb (db);
    }

    /** Three significant digits: 47.3 Hz, 180 Hz, 3.15 kHz, 12.4 kHz. */
    juce::String formatHz (float hz)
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

        if (number.containsChar ('.'))
            number = number.trimCharactersAtEnd ("0").trimCharactersAtEnd (".");

        return number + unit;
    }

    const char* stateName (int s) noexcept
    {
        switch ((State) s)
        {
            case State::noReference: return "NO REFERENCE";
            case State::guard:       return "GUARD";
            case State::listening:   return "LISTENING";
            case State::learning:    return "LEARNING";
            case State::hold:        return "HOLD";
            case State::localSource: return "LOCAL SOURCE";
            case State::tracking:    return "TRACKING";
        }
        return "";
    }

    juce::Colour laneColour (int s) noexcept
    {
        switch ((State) s)
        {
            case State::learning:    return theme::amber;
            case State::tracking:    return theme::cyan.withAlpha (0.5f);
            case State::hold:        return theme::cyan;
            case State::localSource: return theme::textDim;
            case State::guard:       return theme::warn;
            case State::listening:   return theme::lineStrong;
            case State::noReference: return theme::hairline;
        }
        return theme::hairline;
    }

    /** Ring position of column c (also for the not-yet-written columns before the first one). */
    int ringX (juce::int64 c, int columns) noexcept
    {
        return (int) (((c % columns) + columns) % columns);
    }

    const juce::String& liveTooltip()
    {
        static const juce::String s = "Removal timeline: the last 10 s, newest at the right\n"
                                      "Amber: bleed level in the input per band, " + minusSign() + "80 to "
                                      + minusSign() + "20 dBFS\n"
                                      "Cyan outline: bleed still leaking at the output (above "
                                      + minusSign() + "60 dBFS)\n"
                                      "Bottom lane: engine state. Click to freeze and inspect";
        return s;
    }
}

//==============================================================================
TimelineView::TimelineView()
{
    // Amber intensity ramp, starting from the plot background
    for (size_t i = 0; i < ramp.size(); ++i)
    {
        const float t = std::pow ((float) i / (float) (ramp.size() - 1), kRampGamma);
        ramp[i] = theme::plotBg.interpolatedWith (theme::amber, t).getPixelARGB();
    }
    emptyPixel = theme::plotBg.getPixelARGB();
    edgePixel  = theme::cyan.getPixelARGB();

    setWantsKeyboardFocus (true);
    setMouseClickGrabsKeyboardFocus (false);
    setMouseCursor (juce::MouseCursor::PointingHandCursor);
    setTitle ("Removal timeline");
    setDescription ("The last 10 seconds per frequency band: bleed level in the input (amber) and where it still "
                    "leaks at the output (cyan outline), with the engine state below. Press to freeze or resume.");
}

TimelineView::~TimelineView() = default;

//==============================================================================
// History

void TimelineView::clearHistory (History& h, int columns)
{
    h.columns = juce::jmax (0, columns);
    h.total = 0;
    h.serial = ++serialCounter;
    const auto values = (size_t) h.columns * (size_t) kMaxBands;
    h.bleed.assign (values, kSilentDb);
    h.residual.assign (values, kSilentDb);
    h.leak.assign (values, kSilentDb);
    h.dominant.assign (values, 0);
    h.state.assign ((size_t) h.columns, (uint8_t) State::noReference);

    if (&h == &live)
        leakEnvelope.fill (kSilentDb);
}

void TimelineView::writeColumns (int count, uint8_t columnState)
{
    const float release = kLeakReleaseDbPerSec * (float) kSpanSeconds / (float) live.columns;   // dB per column

    for (int i = 0; i < count; ++i)
    {
        // Leak envelope: instant attack, linear release in dB
        for (size_t b = 0; b < leakEnvelope.size(); ++b)
            leakEnvelope[b] = juce::jmax (inLeak[b], juce::jmax (kSilentDb, leakEnvelope[b] - release));

        const int slot = live.slotOf (live.total);
        const auto offset = (std::ptrdiff_t) slot * kMaxBands;
        std::copy (inBleed.begin(), inBleed.end(), live.bleed.begin() + offset);
        std::copy (inResidual.begin(), inResidual.end(), live.residual.begin() + offset);
        std::copy (leakEnvelope.begin(), leakEnvelope.end(), live.leak.begin() + offset);
        std::copy (inDominant.begin(), inDominant.end(), live.dominant.begin() + offset);
        live.state[(size_t) slot] = columnState;
        ++live.total;
    }
}

void TimelineView::pushFrame (const GoboTelemetry& t)
{
    if (t.frameCounter == lastFrameCounter)
        return;   // nothing new has been published

    // Frames published since the last call; a counter that went backwards means the engine restarted
    const unsigned frames = (lastFrameCounter == 0 || t.frameCounter < lastFrameCounter) ? 1u
                                                                                        : t.frameCounter - lastFrameCounter;
    lastFrameCounter = t.frameCounter;

    const int nb = juce::jlimit (0, kMaxBands, t.numBands);
    if (live.columns <= 0 || nb == 0)
        return;

    // A different band layout (sample-rate change) invalidates everything recorded so far
    bool newLayout = nb != live.numBands;
    for (int b = 0; b < nb && ! newLayout; ++b)
        newLayout = std::abs (live.bandHz[(size_t) b] - t.bandHz[(size_t) b]) > 0.01f;

    if (newLayout)
    {
        clearHistory (live, live.columns);
        live.numBands = nb;
        live.bandHz.fill (0.0f);
        for (int b = 0; b < nb; ++b)
            live.bandHz[(size_t) b] = std::isfinite (t.bandHz[(size_t) b]) ? t.bandHz[(size_t) b] : 0.0f;
        columnCarry = 0.0;

        if (! frozen)
            repaint();   // the band axis changes too
    }

    // Advance by the audio time that actually elapsed: every published frame covers two hops
    const double rate = (std::isfinite (t.sampleRate) && t.sampleRate > 1000.0) ? t.sampleRate : 48000.0;
    const double frameSeconds = kHopsPerFrame * (double) juce::jmax (1, t.hop) / rate;
    columnCarry += (double) frames * frameSeconds * (double) live.columns / kSpanSeconds;

    if (columnCarry < 1.0)
        return;

    const bool overflow = columnCarry >= (double) live.columns;
    const int count = overflow ? live.columns : (int) columnCarry;
    columnCarry = overflow ? 0.0 : columnCarry - (double) count;

    // The published output level includes the wanted source: where that source dominates a band,
    // the level says nothing about leaking bleed, so it does not feed the outline there
    for (size_t b = 0; b < (size_t) kMaxBands; ++b)
    {
        const bool used = b < (size_t) nb;
        inBleed[b]    = used ? sanitiseDb (t.bleedDb[b]) : kSilentDb;
        inResidual[b] = used ? sanitiseDb (t.residualOutDb[b]) : kSilentDb;
        inDominant[b] = used && t.localDominant[b] != 0 ? 1 : 0;
        inLeak[b]     = inDominant[b] != 0 ? kSilentDb : inResidual[b];
    }

    writeColumns (count, (uint8_t) juce::jlimit (0, kNumStates - 1, (int) t.state));

    if (! frozen)
        repaint (plotArea.getUnion (laneArea));
}

//==============================================================================
// Freeze and hover

void TimelineView::setFrozen (bool shouldFreeze)
{
    if (frozen == shouldFreeze)
        return;

    if (shouldFreeze)
        frozenHistory = live;   // the view keeps this snapshot; live keeps recording

    frozen = shouldFreeze;
    setMouseCursor (frozen ? juce::MouseCursor::CrosshairCursor : juce::MouseCursor::PointingHandCursor);

    clearHover();
    if (frozen && isMouseOver())
        updateHover (getMouseXYRelative().toFloat());

    repaint();

    if (auto* handler = getAccessibilityHandler())
        handler->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
}

void TimelineView::mouseDown (const juce::MouseEvent& e)
{
    if (e.mods.isLeftButtonDown())
        setFrozen (! frozen);
}

void TimelineView::mouseMove (const juce::MouseEvent& e)
{
    updateHover (e.position);
}

void TimelineView::mouseExit (const juce::MouseEvent&)
{
    clearHover();
}

bool TimelineView::keyPressed (const juce::KeyPress& key)
{
    if (key == juce::KeyPress::spaceKey || key == juce::KeyPress::returnKey)
    {
        setFrozen (! frozen);
        return true;
    }

    if (key == juce::KeyPress::escapeKey && frozen)
    {
        setFrozen (false);
        return true;
    }

    return false;
}

void TimelineView::clearHover()
{
    if (hoverColumn < 0 && readoutText.isEmpty())
        return;

    hoverColumn = -1;
    hoverBand = -1;
    readoutText.clear();
    repaint (plotArea.getUnion (laneArea));
}

void TimelineView::updateHover (juce::Point<float> pos)
{
    const auto& h = shown();
    juce::int64 column = -1;
    int band = -1;

    if (frozen && h.numBands > 0 && plotArea.getUnion (laneArea).toFloat().contains (pos))
    {
        column = h.oldest() + (juce::int64) std::floor (pos.x - plot.getX());
        if (! h.holds (column))
            column = -1;

        if (column >= 0 && pos.y < plot.getBottom())
            band = juce::jlimit (0, h.numBands - 1,
                                 juce::roundToInt ((plot.getBottom() - pos.y) / plot.getHeight() * (float) h.numBands - 0.5f));
    }

    if (column == hoverColumn && band == hoverBand)
        return;

    hoverColumn = column;
    hoverBand = band;
    readoutText = column >= 0 ? describeColumn (h, column, band) : juce::String();
    repaint (plotArea.getUnion (laneArea));
}

juce::String TimelineView::describeColumn (const History& h, juce::int64 column, int band) const
{
    const double columnsPerSecond = (double) h.columns / kSpanSeconds;
    const double ago = (double) (h.total - 1 - column) / columnsPerSecond;
    const int slot = h.slotOf (column);

    juce::String s (ago < 0.05 ? juce::String ("now") : minusSign() + juce::String (ago, 1) + " s");

    if (band >= 0)
    {
        const auto b = (size_t) band;
        const float bleed = h.bleedAt (slot)[b];
        s << separator() << formatHz (h.bandHz[b]) << separator();

        if (bleed <= kReadoutFloorDb)
            s << "no bleed";
        else if (h.dominantAt (slot)[b] != 0)
            s << "bleed " << formatLevel (bleed) << " dBFS" << separator() << "source dominant";
        else
            s << "bleed " << formatLevel (bleed) << arrow() << formatLevel (h.residualAt (slot)[b]) << " dBFS";
    }

    s << separator() << stateName (h.state[(size_t) slot]);
    return s;
}

juce::String TimelineView::getTooltip()
{
    // While frozen the hover readout does the explaining; a tooltip would cover it
    return frozen ? juce::String() : liveTooltip();
}

std::unique_ptr<juce::AccessibilityHandler> TimelineView::createAccessibilityHandler()
{
    struct Value final : juce::AccessibilityTextValueInterface
    {
        explicit Value (TimelineView& v) : owner (v) {}
        bool isReadOnly() const override { return true; }
        juce::String getCurrentValueAsString() const override { return owner.isFrozen() ? "Frozen" : "Live, last 10 seconds"; }
        void setValueAsString (const juce::String&) override {}
        TimelineView& owner;
    };

    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::image,
        juce::AccessibilityActions().addAction (juce::AccessibilityActionType::press, [this] { setFrozen (! frozen); }),
        juce::AccessibilityHandler::Interfaces { std::make_unique<Value> (*this) });
}

//==============================================================================
// Geometry

void TimelineView::resized()
{
    const auto r = getLocalBounds();
    const int plotX = kPadX + kInfoW + kAxisW + kAxisGap;
    const int laneY = r.getBottom() - kBottom - kLaneH;

    plotArea = juce::Rectangle<int>::leftTopRightBottom (plotX, kTop,
                                                         juce::jmax (plotX + 1, r.getRight() - kPadX),
                                                         juce::jmax (kTop + 1, laneY - kLaneGap));
    laneArea = { plotArea.getX(), laneY, plotArea.getWidth(), kLaneH };
    plot = plotArea.toFloat();
    lane = laneArea.toFloat();
    background = {};

    // One history column per plot pixel at 1x
    if (plotArea.getWidth() != live.columns)
    {
        setFrozen (false);
        clearHistory (live, plotArea.getWidth());
        columnCarry = 0.0;
        heatmap = {};
    }

    clearHover();
}

float TimelineView::bandToY (float bandPos, int numBands) const noexcept
{
    return plot.getBottom() - (bandPos + 0.5f) / (float) juce::jmax (1, numBands) * plot.getHeight();
}

float TimelineView::hzToBandPos (const History& h, float hz) const noexcept
{
    const int nb = h.numBands;
    if (nb < 2)
        return -1.0f;

    const auto& f = h.bandHz;
    if (! (hz >= f[0] && hz <= f[(size_t) nb - 1]))
        return -1.0f;

    for (size_t b = 0; b + 1 < (size_t) nb; ++b)
    {
        if (hz <= f[b + 1])
        {
            const float lo = std::log (juce::jmax (1.0f, f[b]));
            const float hi = std::log (juce::jmax (1.0f, f[b + 1]));
            const float t = hi > lo ? (std::log (hz) - lo) / (hi - lo) : 0.0f;
            return (float) b + juce::jlimit (0.0f, 1.0f, t);
        }
    }

    return (float) (nb - 1);
}

//==============================================================================
// Heatmap ring image

void TimelineView::mapRows (const History& h, int rows)
{
    const auto n = (size_t) rows;
    rowBand.resize (n);
    rowFrac.resize (n);
    leakPrev.resize (n);
    leakCur.resize (n);
    leakNext.resize (n);

    // Row 0 is the top; band b is centred at (b + 0.5) / numBands from the bottom
    const int nb = juce::jmax (1, h.numBands);
    for (int r = 0; r < rows; ++r)
    {
        const float pos = juce::jlimit (0.0f, (float) (nb - 1),
                                        ((float) (rows - r) - 0.5f) / (float) rows * (float) nb - 0.5f);
        const int b0 = juce::jmin ((int) pos, juce::jmax (0, nb - 2));
        rowBand[(size_t) r] = b0;
        rowFrac[(size_t) r] = nb > 1 ? pos - (float) b0 : 0.0f;
    }
}

float TimelineView::sampleRow (const float* bands, int row) const noexcept
{
    const auto r = (size_t) row;
    const auto b0 = (size_t) rowBand[r];
    return bands[b0] + (bands[b0 + 1] - bands[b0]) * rowFrac[r];
}

void TimelineView::computeLeak (const History& h, juce::int64 column, std::vector<uint8_t>& out) const
{
    if (! h.holds (column))
    {
        std::fill (out.begin(), out.end(), (uint8_t) 0);
        return;
    }

    const float* leakBands = h.leakAt (h.slotOf (column));
    for (size_t r = 0; r < out.size(); ++r)
        out[r] = sampleRow (leakBands, (int) r) > kLeakDb ? 1 : 0;
}

bool TimelineView::isLeakEdge (int row) const noexcept
{
    const auto r = (size_t) row;
    if (leakCur[r] == 0)
        return false;

    // Inner outline: a leaking pixel next to a non-leaking one (left, right, or within edgeRows vertically)
    if (leakPrev[r] == 0 || leakNext[r] == 0)
        return true;

    const int rows = (int) leakCur.size();
    for (int d = 1; d <= edgeRows; ++d)
        if ((row - d >= 0 && leakCur[(size_t) (row - d)] == 0) || (row + d < rows && leakCur[(size_t) (row + d)] == 0))
            return true;

    return false;
}

void TimelineView::renderColumn (juce::Image::BitmapData& data, int x, const History& h, juce::int64 column)
{
    const int rows = data.height;
    const auto pixel = [&data, x] (int row) { return reinterpret_cast<juce::PixelARGB*> (data.getPixelPointer (x, row)); };

    if (! h.holds (column) || h.numBands <= 0)
    {
        for (int r = 0; r < rows; ++r)
            *pixel (r) = emptyPixel;
        return;
    }

    // A neighbour that is not held (scrolled out, or not arrived yet) counts as equal: no edge
    // against it. The next column's arrival redraws this one with its real right-hand edge.
    computeLeak (h, column, leakCur);
    if (h.holds (column - 1)) computeLeak (h, column - 1, leakPrev); else leakPrev = leakCur;
    if (h.holds (column + 1)) computeLeak (h, column + 1, leakNext); else leakNext = leakCur;

    const float* bleedBands = h.bleedAt (h.slotOf (column));
    constexpr float span = kBleedTopDb - kBleedFloorDb;

    for (int r = 0; r < rows; ++r)
    {
        if (isLeakEdge (r))
        {
            *pixel (r) = edgePixel;
            continue;
        }

        const float t = (sampleRow (bleedBands, r) - kBleedFloorDb) / span;
        *pixel (r) = ramp[(size_t) juce::jlimit (0, (int) ramp.size() - 1, juce::roundToInt (t * (float) (ramp.size() - 1)))];
    }
}

void TimelineView::updateHeatmap (float scale, const History& h)
{
    const int cols = h.columns;
    if (cols <= 0 || cols != plotArea.getWidth())
        return;

    const int rows = juce::jmax (1, juce::roundToInt (plot.getHeight() * scale));
    const bool newImage = heatmap.isNull() || heatmap.getWidth() != cols || heatmap.getHeight() != rows;

    if (newImage)
    {
        heatmap = juce::Image (juce::Image::ARGB, cols, rows, false, juce::SoftwareImageType());
        strip   = juce::Image (juce::Image::ARGB, cols, rows, false, juce::SoftwareImageType());
    }

    if (newImage || heatmapSerial != h.serial || ! juce::approximatelyEqual (heatmapScale, scale))
    {
        heatmapSerial = h.serial;
        heatmapScale = scale;
        edgeRows = juce::jmax (1, juce::roundToInt (scale));   // the outline stays 1 px at 1x
        mapRows (h, rows);
        renderedTotal = -1;
    }

    if (renderedTotal == h.total)
        return;

    if (renderedTotal < 0 || renderedTotal > h.total || h.total - renderedTotal >= cols)
    {
        juce::Image::BitmapData data (heatmap, juce::Image::BitmapData::writeOnly);
        for (auto c = h.oldest(); c < h.total; ++c)
            renderColumn (data, ringX (c, cols), h, c);
    }
    else
    {
        // The previous newest column is redrawn too: its right-hand outline depends on the new one
        for (auto c = juce::jmax (renderedTotal - 1, h.oldest()); c < h.total; ++c)
        {
            juce::Image::BitmapData data (heatmap, ringX (c, cols), 0, 1, rows, juce::Image::BitmapData::writeOnly);
            renderColumn (data, 0, h, c);
        }
    }

    renderedTotal = h.total;
    stripDirty = true;
}

void TimelineView::updateStrip (const History& h)
{
    if (! stripDirty || heatmap.isNull() || strip.isNull())
        return;

    // Two-part blit: ring slots [start, cols) are the oldest columns, [0, start) the newest
    const int cols = heatmap.getWidth(), rows = heatmap.getHeight();
    const int start = ringX (h.total, cols);
    const auto older = (size_t) (cols - start) * sizeof (juce::PixelARGB);
    const auto newer = (size_t) start * sizeof (juce::PixelARGB);

    const juce::Image::BitmapData src (heatmap, juce::Image::BitmapData::readOnly);
    juce::Image::BitmapData dst (strip, juce::Image::BitmapData::writeOnly);
    jassert (src.pixelStride == (int) sizeof (juce::PixelARGB) && dst.pixelStride == (int) sizeof (juce::PixelARGB));

    for (int r = 0; r < rows; ++r)
    {
        auto* out = dst.getLinePointer (r);
        std::memcpy (out, src.getPixelPointer (start, r), older);
        std::memcpy (out + older, src.getLinePointer (r), newer);
    }

    stripDirty = false;
}

//==============================================================================
// Drawing

void TimelineView::rebuildBackground (float scale, const History& h)
{
    const int w = juce::jmax (1, juce::roundToInt ((float) getWidth() * scale));
    const int ht = juce::jmax (1, juce::roundToInt ((float) getHeight() * scale));

    background = juce::Image (juce::Image::ARGB, w, ht, true);
    backgroundScale = scale;
    backgroundSerial = h.serial;

    juce::Graphics g (background);
    g.addTransform (juce::AffineTransform::scale ((float) w / (float) getWidth(), (float) ht / (float) getHeight()));
    renderBackground (g, scale, h);
}

void TimelineView::renderBackground (juce::Graphics& g, float scale, const History& h) const
{
    // Hairlines snap to whole physical pixels so they stay crisp at any UI scale
    const auto snap = [scale] (float v) { return std::round (v * scale) / scale; };
    const float px = juce::jmax (1.0f, std::round (scale)) / scale;

    theme::drawPanel (g, getLocalBounds().toFloat());
    theme::drawSectionLabel (g, "Timeline", { kPadX, kTop, kInfoW, 13 });

    // Legend: amber ramp = bleed level, cyan outline = still leaking
    const float sx = (float) kPadX;
    const juce::Rectangle<float> bleedSwatch (sx, kLegendBleedY - kSwatchH * 0.5f, kSwatchW, kSwatchH);
    const juce::Rectangle<float> leakSwatch  (sx, kLegendLeakY - kSwatchH * 0.5f, kSwatchW, kSwatchH);

    g.setGradientFill (juce::ColourGradient (theme::plotBg.interpolatedWith (theme::amber, 0.12f), bleedSwatch.getX(), 0.0f,
                                             theme::amber, bleedSwatch.getRight(), 0.0f, false));
    g.fillRect (bleedSwatch);
    g.setColour (theme::plotBg.interpolatedWith (theme::amber, 0.5f));
    g.fillRect (leakSwatch);
    g.setColour (theme::cyan);
    g.drawRect (leakSwatch, px);

    g.setColour (theme::textDim);
    g.setFont (theme::ui (10.5f));
    const float textX = sx + kSwatchW + 5.0f, textW = (float) (kPadX + kInfoW) - textX;
    g.drawText ("Bleed",   juce::Rectangle<float> (textX, kLegendBleedY - 6.0f, textW, 12.0f), juce::Justification::centredLeft, false);
    g.drawText ("Leaking", juce::Rectangle<float> (textX, kLegendLeakY - 6.0f,  textW, 12.0f), juce::Justification::centredLeft, false);

    // Wells for the heatmap and the state lane
    g.setColour (theme::plotBg);
    g.fillRect (plot);
    g.fillRect (lane);

    // Band axis (ERB bands, so the labels sit at the bands' centre frequencies)
    const float labelRight = plot.getX() - 6.0f;
    g.setFont (theme::mono (9.5f));
    struct Tick { float hz; const char* label; };
    static constexpr Tick ticks[] = { { 100.0f, "100 Hz" }, { 1000.0f, "1 kHz" }, { 10000.0f, "10 kHz" } };
    for (const auto& tick : ticks)
    {
        const float pos = hzToBandPos (h, tick.hz);
        if (pos < 0.0f)
            continue;

        const float y = snap (bandToY (pos, h.numBands));
        g.setColour (theme::lineStrong);
        g.fillRect (juce::Rectangle<float> (plot.getX() - 4.0f, y, 3.0f, px));
        g.setColour (theme::textDim);
        const float labelY = juce::jlimit (plot.getY() + 5.0f, plot.getBottom() - 5.0f, y);
        g.drawText (tick.label, juce::Rectangle<float> (labelRight - (float) kAxisW, labelY - 5.0f, (float) kAxisW, 10.0f),
                    juce::Justification::centredRight, false);
    }

    g.setColour (theme::textFaint);
    g.setFont (theme::ui (9.5f));
    g.drawText ("State", juce::Rectangle<float> (labelRight - (float) kAxisW, lane.getCentreY() - 5.0f, (float) kAxisW, 10.0f),
                juce::Justification::centredRight, false);

    // Second ticks between the heatmap and the lane, every 1 s (5 s brighter)
    const float columnsPerSecond = plot.getWidth() / (float) kSpanSeconds;
    for (int s = 1; s < (int) kSpanSeconds; ++s)
    {
        const float x = snap (plot.getRight() - (float) s * columnsPerSecond);
        g.setColour (s % 5 == 0 ? theme::textFaint : theme::lineStrong);
        g.fillRect (juce::Rectangle<float> (x, plot.getBottom() + px, px, lane.getY() - plot.getBottom() - px));
    }
}

void TimelineView::drawHeatmap (juce::Graphics& g, const History& h, float scale) const
{
    if (strip.isNull() || h.columns != strip.getWidth())
        return;

    juce::Graphics::ScopedSaveState state (g);

    // Whole-number scales keep columns crisp; fractional ones interpolate so scrolling does not shimmer
    const bool wholeScale = std::abs (scale - std::round (scale)) < 0.01f;
    g.setImageResamplingQuality (wholeScale ? juce::Graphics::lowResamplingQuality : juce::Graphics::mediumResamplingQuality);
    g.drawImage (strip, plotArea.getX(), plotArea.getY(), plotArea.getWidth(), plotArea.getHeight(),
                 0, 0, strip.getWidth(), strip.getHeight());
}

void TimelineView::drawStateLane (juce::Graphics& g, const History& h) const
{
    if (h.columns <= 0 || h.total <= 0)
        return;

    const auto first = juce::jmax ((juce::int64) 0, h.oldest());
    const auto xOf = [&] (juce::int64 c) { return plot.getX() + (float) (c - h.oldest()); };

    // One rectangle per run of equal state
    int runState = -1;
    auto runStart = first;
    for (auto c = first; c <= h.total; ++c)
    {
        const int s = c < h.total ? (int) h.state[(size_t) h.slotOf (c)] : -1;
        if (s == runState)
            continue;

        if (runState >= 0)
        {
            g.setColour (laneColour (runState));
            g.fillRect (juce::Rectangle<float> (xOf (runStart), lane.getY(), (float) (c - runStart), lane.getHeight()));
        }

        runState = s;
        runStart = c;
    }
}

void TimelineView::drawStatus (juce::Graphics& g) const
{
    const juce::Rectangle<float> r ((float) kPadX, plot.getBottom() - 11.0f, (float) kInfoW, 11.0f);
    if (! g.clipRegionIntersects (r.getSmallestIntegerContainer()))
        return;

    if (frozen)
    {
        // Pause glyph + label
        g.setColour (theme::text);
        g.fillRect (juce::Rectangle<float> (r.getX() + 0.5f, r.getCentreY() - 3.5f, 2.0f, 7.0f));
        g.fillRect (juce::Rectangle<float> (r.getX() + 4.5f, r.getCentreY() - 3.5f, 2.0f, 7.0f));
        g.setFont (theme::ui (10.5f, true));
        g.drawText ("Frozen", r.withTrimmedLeft (11.0f), juce::Justification::centredLeft, false);
    }
    else
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::ui (10.5f));
        g.drawText ("Last 10 s", r, juce::Justification::centredLeft, false);
    }
}

void TimelineView::drawReadout (juce::Graphics& g, const History& h) const
{
    if (hoverColumn < 0 || ! h.holds (hoverColumn) || readoutText.isEmpty())
        return;

    // Cursor: column hairline through heatmap and lane, band guide across the heatmap
    const float x = plot.getX() + (float) (hoverColumn - h.oldest());
    g.setColour (theme::text.withAlpha (0.6f));
    g.fillRect (juce::Rectangle<float> (x, plot.getY(), 1.0f, lane.getBottom() - plot.getY()));

    float bandY = plot.getCentreY();
    if (hoverBand >= 0)
    {
        bandY = bandToY ((float) hoverBand, h.numBands);
        g.setColour (theme::text.withAlpha (0.3f));
        g.fillRect (juce::Rectangle<float> (plot.getX(), bandY - 0.5f, plot.getWidth(), 1.0f));
    }

    // Chip on the side away from the cursor
    const auto font = theme::mono (10.0f);
    const float w = std::ceil (juce::GlyphArrangement::getStringWidth (font, readoutText)) + 14.0f;
    float chipX = x + 8.0f;
    if (chipX + w > plot.getRight() - 2.0f)
        chipX = x - 8.0f - w;
    chipX = juce::jmax (plot.getX() + 2.0f, chipX);

    const bool cursorHigh = hoverBand >= 0 && bandY < plot.getCentreY();
    const float chipY = cursorHigh ? plot.getBottom() - 3.0f - kChipH : plot.getY() + 3.0f;
    const juce::Rectangle<float> chip (chipX, chipY, w, kChipH);

    g.setColour (theme::raised.withAlpha (0.96f));
    g.fillRoundedRectangle (chip, 3.0f);
    g.setColour (theme::lineStrong);
    g.drawRoundedRectangle (chip.reduced (0.5f), 3.0f, 1.0f);
    g.setColour (theme::text);
    g.setFont (font);
    g.drawText (readoutText, chip.reduced (7.0f, 0.0f), juce::Justification::centredLeft, false);
}

void TimelineView::paint (juce::Graphics& g)
{
    if (getWidth() <= 0 || getHeight() <= 0)
        return;

    const auto& hist = shown();

    // The editor scales the whole UI with a transform: render cached layers at the physical scale
    const float scale = juce::jlimit (0.5f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (background.isNull() || ! juce::approximatelyEqual (scale, backgroundScale) || backgroundSerial != hist.serial)
        rebuildBackground (scale, hist);

    g.drawImageTransformed (background, juce::AffineTransform::scale ((float) getWidth()  / (float) background.getWidth(),
                                                                      (float) getHeight() / (float) background.getHeight()));

    updateHeatmap (scale, hist);
    updateStrip (hist);
    drawHeatmap (g, hist, scale);
    drawStateLane (g, hist);

    if (hist.total == 0)
    {
        g.setColour (theme::textFaint);
        g.setFont (theme::ui (11.0f));
        g.drawText ("Waiting for audio", plot, juce::Justification::centred, false);
    }

    // Frame: focus ring when focused, brighter while frozen
    const float px = juce::jmax (1.0f, std::round (scale)) / scale;
    g.setColour (hasKeyboardFocus (false) ? theme::amber.withAlpha (0.7f)
                                          : frozen ? theme::text.withAlpha (0.45f) : theme::hairline);
    g.drawRect (plot.expanded (px), px);

    drawStatus (g);

    if (frozen)
        drawReadout (g, hist);
}
