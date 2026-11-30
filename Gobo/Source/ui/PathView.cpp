#include "PathView.h"
#include "Theme.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace
{
    constexpr float  kMinPathPeak     = 1.0e-4f;  // -80 dB: below this a path counts as not learned yet
    constexpr float  kScaleHeadroom   = 1.1f;     // left axis full scale = peak x 1.1
    constexpr float  kScaleRise       = 0.5f;     // per timer tick: grow promptly so the peak never clips for long
    constexpr float  kScaleFall       = 0.1f;     // per timer tick: shrink calmly
    constexpr float  kScaleSnap       = 0.01f;    // within 1 % of the target the glide ends (invisible)
    constexpr float  kScaleShrinkBand = 0.8f;     // shrink only once the peak fell below 80 % of the full scale
    constexpr double kMetresPerMs     = 0.343;    // speed of sound, 343 m/s
    constexpr float  kDecayRangeDb    = 60.0f;    // right axis: 0 .. -60 dB
    constexpr double kWarnShowMs      = 1200.0;   // the warning condition must hold this long to show ...
    constexpr double kWarnHideMs      = 600.0;    // ... and be clear this long to hide again
    constexpr int    kMaxColumns      = 4096;
    constexpr float  kMinLabelSpacing = 56.0f;    // px between tick labels

    // Layout at 1x: padding, header row, axis gutters
    constexpr int   kPad = 10, kHeaderH = 26, kTopAxisH = 12, kBottomAxisH = 22, kLeftAxisW = 38, kRightAxisW = 26;
    constexpr float kChipY = 4.0f, kChipH = 18.0f, kLabelH = 11.0f;

    constexpr juce::juce_wchar kMinus = 0x2212, kDot = 0x00b7, kApprox = 0x2248, kTimes = 0x00d7,
                               kEmDash = 0x2014, kEnDash = 0x2013, kEllipsis = 0x2026;

    juce::String uchar (juce::juce_wchar c) { return juce::String::charToString (c); }
    juce::String separator (bool wide)      { return wide ? "  " + uchar (kDot) + "  " : " " + uchar (kDot) + " "; }

    juce::Font axisFont()      { return theme::mono (9.5f); }
    juce::Font axisTitleFont() { return theme::ui (9.5f); }
    juce::Font legendFont()    { return theme::ui (10.5f); }
    juce::Font rt60Font()      { return theme::mono (10.5f); }
    juce::Font hoverFont()     { return theme::mono (10.0f); }
    juce::Font sectionFont()   { return theme::ui (10.5f, true).withExtraKerningFactor (0.08f); }

    /** Fixed-decimal number with a typographic minus. Rounds first, so it never prints "-0.00". */
    juce::String formatNumber (double v, int decimals, bool explicitPlus = false)
    {
        if (! std::isfinite (v))
            return uchar (kEnDash);

        const double scale = std::pow (10.0, (double) decimals);
        const double r = std::round (v * scale) / scale;
        const double mag = std::abs (r);
        const auto digits = decimals > 0 ? juce::String (mag, decimals) : juce::String (juce::roundToInt (mag));

        if (r < 0.0)                 return uchar (kMinus) + digits;
        if (r > 0.0 && explicitPlus) return "+" + digits;
        return digits;
    }

    /** 1, 2 or 5 x 10^k, at least `rough`. */
    double niceStep (double rough)
    {
        if (! (rough > 0.0) || ! std::isfinite (rough))
            return 1.0;

        const double p = std::pow (10.0, std::floor (std::log10 (rough)));
        const double m = rough / p;
        return (m <= 1.0 ? 1.0 : m <= 2.0 ? 2.0 : m <= 5.0 ? 5.0 : 10.0) * p;
    }

    int decimalsFor (double step)
    {
        return step >= 1.0 ? 0 : juce::jlimit (0, 6, (int) std::ceil (-std::log10 (step) - 1.0e-9));
    }

    /** Places centred labels left to right, dropping any that would leave [minX, maxX]
        or crowd the previous one. */
    struct LabelRow
    {
        LabelRow (float minimumX, float maximumX) : minX (minimumX), maxX (maximumX) {}

        bool place (float centreX, float width, float& left)
        {
            left = centreX - 0.5f * width;
            if (left < minX || left + width > maxX || left < lastRight + 8.0f)
                return false;

            lastRight = left + width;
            return true;
        }

        float minX, maxX, lastRight = -1.0e9f;
    };
}

//==============================================================================
PathView::WarningChip::WarningChip()
    : juce::Button ("Find offset")
{
    setTitle ("Find offset");
    setDescription ("Reference late or offset: raise Lookahead or use Find offset");
    setTooltip ("Measures the delay between the reference and the mic so it can be applied");
    setWantsKeyboardFocus (true);
    setMouseCursor (juce::MouseCursor::PointingHandCursor);

    juce::AttributedString s;
    s.setWordWrap (juce::AttributedString::none);
    s.setJustification (juce::Justification::centredLeft);
    s.append ("Reference late or offset " + uchar (kEmDash) + " raise Lookahead or use ", theme::ui (11.0f), theme::text);
    s.append ("Find offset", theme::ui (11.0f, true), theme::text);
    layout.createLayout (s, 2000.0f);

    // 9 px pad + 12 px glyph + 7 px gap + text + 8 px pad
    preferredWidth = (int) std::ceil (layout.getWidth()) + 36;
}

void PathView::WarningChip::resized()
{
    // Outlined warning triangle with an exclamation mark
    const float cx = 15.0f, cy = (float) getHeight() * 0.5f;
    glyph.clear();
    glyph.startNewSubPath (cx, cy - 5.5f);
    glyph.lineTo (cx + 6.0f, cy + 5.0f);
    glyph.lineTo (cx - 6.0f, cy + 5.0f);
    glyph.closeSubPath();
    juce::PathStrokeType (1.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded).createStrokedPath (glyph, glyph);
    glyph.addRectangle (cx - 0.6f, cy - 2.2f, 1.2f, 3.6f);
    glyph.addRectangle (cx - 0.6f, cy + 2.4f, 1.2f, 1.2f);
}

void PathView::WarningChip::paintButton (juce::Graphics& g, bool isHighlighted, bool isDown)
{
    const auto r = getLocalBounds().toFloat().reduced (0.5f);

    g.setColour (isHighlighted ? theme::raised.brighter (0.08f) : theme::raised);
    g.fillRoundedRectangle (r, 4.0f);
    g.setColour (theme::warn.withAlpha (isDown ? 1.0f : isHighlighted ? 0.95f : 0.8f));
    g.drawRoundedRectangle (r, 4.0f, 1.0f);

    if (hasKeyboardFocus (false))
    {
        g.setColour (theme::amber.withAlpha (0.7f));
        g.drawRoundedRectangle (r.reduced (1.5f), 3.0f, 1.0f);
    }

    g.setColour (theme::warn);
    g.fillPath (glyph);
    layout.draw (g, r.withTrimmedLeft (28.0f).withTrimmedRight (8.0f));
}

//==============================================================================
PathView::PathView()
{
    setOpaque (false);
    setTitle ("Path");
    setHelpText ("Learned acoustic path from the reference to the mic: direct-path delay, distance, "
                 "polarity, level and decay.");
    setDescription ("No path learned yet");

    sectionLabelWidth = juce::GlyphArrangement::getStringWidth (sectionFont(), "PATH");
    refLegendWidth    = juce::jmax (juce::GlyphArrangement::getStringWidth (legendFont(), "Ref L"),
                                    juce::GlyphArrangement::getStringWidth (legendFont(), "Ref R"));
    rt60LabelWidth    = juce::GlyphArrangement::getStringWidth (legendFont(), "RT60");
    ampFactorWidth    = juce::GlyphArrangement::getStringWidth (axisTitleFont(), uchar (kTimes) + "10");

    warningChip.onClick = [this]
    {
        if (onFindOffset != nullptr)
            onFindOffset();
    };
    addChildComponent (warningChip);

    updateEmptyText();
}

std::unique_ptr<juce::AccessibilityHandler> PathView::createAccessibilityHandler()
{
    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::group);
}

//==============================================================================
void PathView::setPath (const GoboPathSnapshot& snapshot)
{
    if (haveSnapshot && snapshot.serial == lastSerial)
        return;

    lastSerial = snapshot.serial;

    const int count = juce::jlimit (0, 2, snapshot.irCount);
    const int n     = count > 0 ? juce::jlimit (0, GoboPathSnapshot::kMaxIrTaps, snapshot.irLength) : 0;
    const int dec   = juce::jmax (1, snapshot.irDecimation);
    const double rate = snapshot.sampleRate > 0.0 ? snapshot.sampleRate : telemetryRate;

    const bool sameLayout = haveSnapshot && n == irLength && count == irCount && dec == decimation
                         && snapshot.lookaheadSamples == lookahead && snapshot.refOffsetSamples == refOffset
                         && juce::exactlyEqual (rate, sampleRate);

    bool sameTaps = sameLayout;
    for (int c = 0; c < count && sameTaps && n > 0; ++c)
        sameTaps = std::memcmp (snapshot.ir[(size_t) c].data(), taps[(size_t) c].data(), sizeof (float) * (size_t) n) == 0;

    haveSnapshot = true;

    if (sameTaps)
        return;   // the engine republishes an unchanged path (HOLD, transport stopped)

    irLength   = n;
    irCount    = count;
    decimation = dec;
    lookahead  = snapshot.lookaheadSamples;
    refOffset  = snapshot.refOffsetSamples;
    sampleRate = rate;

    for (int c = 0; c < count; ++c)
    {
        const auto& src = snapshot.ir[(size_t) c];
        taps[(size_t) c].assign (src.begin(), src.begin() + n);
    }

    if (! sameLayout)
    {
        updateAxis();
        staticDirty = true;
    }

    analyseTaps();
    retargetScale();
    rebuildGeometry();
    updateReadout();
    layoutLegend();
    updateWarning();
    updateHover();
    repaint();
}

void PathView::setTelemetry (const GoboTelemetry& t)
{
    if (t.sampleRate > 0.0)
        telemetryRate = t.sampleRate;

    refActive = t.refActive;

    if (t.state != state)
    {
        state = t.state;
        updateEmptyText();

        if (! hasPath)
            repaint();
    }

    updateWarning();
}

//==============================================================================
void PathView::updateAxis()
{
    axis = {};

    if (irLength < 2 || ! (sampleRate > 0.0))
        return;

    const double msPerSample = 1000.0 / sampleRate;
    axis.t0    = (double) (refOffset - lookahead) * msPerSample;
    axis.t1    = ((double) (irLength - 1) * decimation + refOffset - lookahead) * msPerSample;
    axis.tZero = (double) refOffset * msPerSample;
    axis.valid = axis.t1 > axis.t0;
}

void PathView::analyseTaps()
{
    dataPeak = 0.0f;
    float peak0 = 0.0f;

    for (int c = 0; c < irCount; ++c)
    {
        const float* h = taps[(size_t) c].data();
        float peak = 0.0f;
        for (int i = 0; i < irLength; ++i)
            peak = juce::jmax (peak, std::abs (h[i]));

        dataPeak = juce::jmax (dataPeak, peak);
        if (c == 0)
            peak0 = peak;
    }

    hasPath = axis.valid && dataPeak >= kMinPathPeak;

    analysis = irCount > 0 ? PathAnalysis::analyse (taps[0].data(), irLength, decimation, sampleRate, lookahead)
                           : PathAnalysis();

    if (analysis.valid)
    {
        // The model's zero lag sits after the reference offset: report the true acoustic delay.
        analysis.delayMs  += (double) refOffset * 1000.0 / sampleRate;
        analysis.distanceM = juce::jmax (0.0, analysis.delayMs) * kMetresPerMs;
    }

    readoutValid = hasPath && analysis.valid && peak0 >= kMinPathPeak;

    // Schroeder backward integral of trace 0
    energyTail.resize ((size_t) irLength + 1);
    double* tail = energyTail.data();
    tail[irLength] = 0.0;

    if (irCount > 0)
    {
        const float* h = taps[0].data();
        double acc = 0.0;
        for (int i = irLength - 1; i >= 0; --i)
        {
            acc += (double) h[i] * (double) h[i];
            tail[i] = acc;
        }
    }
}

//==============================================================================
void PathView::retargetScale()
{
    if (! hasPath)
    {
        stopTimer();
        ampTarget = 0.0f;
        setAmpScale (0.0f);
        return;
    }

    const float desired = dataPeak * kScaleHeadroom;

    if (! (ampScale > 0.0f))
    {
        // First path: no previous scale to glide from.
        stopTimer();
        ampTarget = desired;
        setAmpScale (desired);
        return;
    }

    // Grow as soon as the peak would approach the top; shrink only once it fell clearly below
    // the scale, so small fluctuations leave the axis still. While gliding, follow the data.
    if (desired > ampScale || desired < kScaleShrinkBand * ampScale || isTimerRunning())
        ampTarget = desired;

    if (std::abs (ampTarget - ampScale) > kScaleSnap * ampTarget && ! isTimerRunning())
        startTimerHz (30);
}

void PathView::timerCallback()
{
    const float rate = ampTarget > ampScale ? kScaleRise : kScaleFall;
    float next = ampScale + (ampTarget - ampScale) * rate;

    if (std::abs (ampTarget - next) <= kScaleSnap * ampTarget)
    {
        next = ampTarget;
        stopTimer();
    }

    setAmpScale (next);
    rebuildWaveform();
    repaint();
}

void PathView::setAmpScale (float newScale)
{
    ampScale = newScale;
    updateAmplitudeLabels();
}

void PathView::updateAmplitudeLabels()
{
    ampExponent.clear();

    if (! (ampScale > 0.0f))
    {
        for (auto& s : ampLabels)
            s.clear();
        return;
    }

    // Plain decimals down to 0.1 full scale (0.14, 1.5, 12); below that the labels share a
    // x10^k factor (6.2 x10^-3) so they stay short enough for the gutter.
    const int k = (int) std::floor (std::log10 ((double) ampScale));
    const int exponent = k < -1 ? k : 0;
    const int decimals = exponent != 0 ? 1 : juce::jlimit (0, 2, 1 - k);
    const double unit = std::pow (10.0, (double) exponent);

    for (int q = 0; q <= 4; ++q)
        ampLabels[(size_t) q] = q == 2 ? juce::String ("0")
                                       : formatNumber ((double) ampScale * (1.0 - 0.5 * q) / unit, decimals, true);

    if (exponent != 0)
    {
        ampExponent = formatNumber ((double) exponent, 0);
        ampExponentWidth = juce::GlyphArrangement::getStringWidth (theme::mono (7.5f), ampExponent);
    }
}

//==============================================================================
float PathView::xForTime (double ms) const noexcept
{
    if (! axis.valid)
        return (float) plotArea.getX();

    return (float) plotArea.getX() + (float) ((ms - axis.t0) / (axis.t1 - axis.t0)) * (float) plotArea.getWidth();
}

double PathView::timeForX (float x) const noexcept
{
    if (! axis.valid || plotArea.getWidth() <= 0)
        return 0.0;

    return axis.t0 + (double) (x - (float) plotArea.getX()) / plotArea.getWidth() * (axis.t1 - axis.t0);
}

float PathView::gridY (int quarter) const noexcept
{
    return (float) (plotArea.getY() + plotArea.getHeight() * quarter / 4);
}

float PathView::axisLabelTop (int quarter) const noexcept
{
    // Labels sit centred on their grid line, except at the frame edges where they stay inside.
    if (quarter <= 0) return (float) plotArea.getY() + 1.0f;
    if (quarter >= 4) return (float) plotArea.getBottom() - kLabelH - 1.0f;
    return gridY (quarter) + 0.5f - 0.5f * kLabelH;
}

//==============================================================================
void PathView::rebuildGeometry()
{
    numPoints = 0;

    if (hasPath && irLength >= 2 && ! plotArea.isEmpty())
    {
        const int n = irLength;
        const int columns = juce::jlimit (16, kMaxColumns, juce::roundToInt ((float) plotArea.getWidth() * pixelScale));
        perTap = n <= columns;
        numPoints = perTap ? n : columns;

        const auto size = (size_t) numPoints;
        if (pointX.size() < size)
        {
            pointX.resize (size);
            pointTap.resize (size);
            for (auto& v : pointHi) v.resize (size);
            for (auto& v : pointLo) v.resize (size);
        }

        const float x0 = (float) plotArea.getX();
        const float tapToX = (float) plotArea.getWidth() / (float) (n - 1);
        float* xs = pointX.data();
        int* tapIndex = pointTap.data();

        for (int p = 0; p < numPoints; ++p)
        {
            // Taps [i0, i1) map to this point; with fewer taps than columns, one tap per point.
            const int i0 = perTap ? p : (int) ((juce::int64) p * n / columns);
            const int i1 = perTap ? p + 1 : juce::jmax (i0 + 1, (int) ((juce::int64) (p + 1) * n / columns));
            tapIndex[p] = (i0 + i1 - 1) / 2;
            xs[p] = x0 + 0.5f * (float) (i0 + i1 - 1) * tapToX;

            for (int c = 0; c < irCount; ++c)
            {
                const float* h = taps[(size_t) c].data();
                float hi = h[i0], lo = h[i0];
                for (int i = i0 + 1; i < i1; ++i)
                {
                    hi = juce::jmax (hi, h[i]);
                    lo = juce::jmin (lo, h[i]);
                }
                pointHi[(size_t) c][(size_t) p] = hi;
                pointLo[(size_t) c][(size_t) p] = lo;
            }
        }
    }

    rebuildWaveform();
    rebuildOverlay();
}

void PathView::rebuildWaveform()
{
    positiveFill.clear();
    negativeFill.clear();
    dualOutline.clear();
    dualDashes.clear();

    if (numPoints < 2 || ! (ampScale > 0.0f))
        return;

    const float top = (float) plotArea.getY(), bottom = (float) plotArea.getBottom();
    const float zeroY = gridY (2) + 0.5f;
    const float pxPerUnit = 0.5f * (float) plotArea.getHeight() / ampScale;
    const auto yFor = [=] (float v) { return juce::jlimit (top - 2.0f, bottom + 2.0f, zeroY - v * pxPerUnit); };
    const float* xs = pointX.data();
    const int last = numPoints - 1;

    // Trace 0: the lobes above and below zero are filled separately (85 % / 55 %). Where the
    // envelope crosses zero between two points the exact crossing is inserted, so both lobes
    // meet on the zero line instead of overlapping.
    const auto addLobe = [&] (juce::Path& path, const float* v, bool above)
    {
        const auto part   = [above] (float a) { return above ? juce::jmax (0.0f, a) : juce::jmin (0.0f, a); };
        const auto inside = [above] (float a) { return above ? a > 0.0f : a < 0.0f; };

        path.startNewSubPath (xs[0], zeroY);
        path.lineTo (xs[0], yFor (part (v[0])));

        for (int p = 1; p <= last; ++p)
        {
            if (inside (v[p - 1]) != inside (v[p]))
            {
                const float f = v[p - 1] / (v[p - 1] - v[p]);
                path.lineTo (xs[p - 1] + f * (xs[p] - xs[p - 1]), zeroY);
            }
            path.lineTo (xs[p], yFor (part (v[p])));
        }

        path.lineTo (xs[last], zeroY);
        path.closeSubPath();
    };

    addLobe (positiveFill, pointHi[0].data(), true);
    addLobe (negativeFill, pointLo[0].data(), false);

    // Trace 1 (dual, Ref R): dashed outline of its envelope
    if (irCount > 1)
    {
        const auto addContour = [&] (const float* v)
        {
            dualOutline.startNewSubPath (xs[0], yFor (v[0]));
            for (int p = 1; p <= last; ++p)
                dualOutline.lineTo (xs[p], yFor (v[p]));
        };

        addContour (pointHi[1].data());
        if (! perTap)
            addContour (pointLo[1].data());

        const float dashes[] = { 3.0f, 2.0f };
        juce::PathStrokeType (1.0f).createDashedStroke (dualDashes, dualOutline, dashes, 2, juce::AffineTransform(), pixelScale);
    }
}

void PathView::rebuildOverlay()
{
    schroederLine.clear();
    schroederStroke.clear();
    markerHead.clear();

    if (! readoutValid || numPoints < 2)
        return;

    // Direct-path marker: hairline at the interpolated peak, small head at the top
    const float top = (float) plotArea.getY();
    markerX = juce::jlimit ((float) plotArea.getX(), (float) plotArea.getRight(), xForTime (analysis.delayMs));
    markerHead.addTriangle (markerX - 3.5f, top, markerX + 3.5f, top, markerX, top + 5.0f);

    // Schroeder decay from the direct path, in dB re the energy at the peak, down to -60 dB
    const int peak = juce::jlimit (0, irLength - 1, analysis.peakIndex);
    const double* tail = energyTail.data();
    const double peakEnergy = tail[peak];

    if (! (peakEnergy > 0.0))
        return;

    const float span = (float) plotArea.getHeight() - 1.0f;
    const auto yForDb = [top, span] (float db) { return top + 0.5f + (-db / kDecayRangeDb) * span; };
    const float* xs = pointX.data();
    const int* tapIndex = pointTap.data();

    float prevX = (float) plotArea.getX() + (float) peak * (float) plotArea.getWidth() / (float) (irLength - 1);
    float prevDb = 0.0f;
    schroederLine.startNewSubPath (prevX, yForDb (0.0f));

    for (int p = 0; p < numPoints; ++p)
    {
        if (tapIndex[p] <= peak)
            continue;

        const auto db = (float) (10.0 * std::log10 (tail[tapIndex[p]] / peakEnergy + 1.0e-30));

        if (db <= -kDecayRangeDb)
        {
            // end exactly on the axis floor
            const float f = (prevDb + kDecayRangeDb) / (prevDb - db);
            schroederLine.lineTo (prevX + f * (xs[p] - prevX), yForDb (-kDecayRangeDb));
            break;
        }

        schroederLine.lineTo (xs[p], yForDb (db));
        prevX = xs[p];
        prevDb = db;
    }

    juce::PathStrokeType (1.0f, juce::PathStrokeType::curved, juce::PathStrokeType::butt)
        .createStrokedPath (schroederStroke, schroederLine, juce::AffineTransform(), pixelScale);
}

//==============================================================================
void PathView::updateReadout()
{
    juce::String delay, samples, distance, peak, polarity;
    rt60Text.clear();

    if (readoutValid)
    {
        delay    = formatNumber (analysis.delayMs, 2);
        samples  = formatNumber (analysis.delayMs * 0.001 * sampleRate, 0);
        distance = formatNumber (analysis.distanceM, analysis.distanceM < 10.0 ? 2 : 1);
        peak     = formatNumber (analysis.peakDb, 1);
        polarity = analysis.inverted ? uchar (kMinus) : juce::String ("+");

        if (analysis.rt60 > 0.0)
            rt60Text = formatNumber (analysis.rt60, analysis.rt60 < 0.1 ? 3 : 2) + " s";
    }

    const auto key = delay + "|" + samples + "|" + distance + "|" + peak + "|" + polarity + "|" + rt60Text;
    if (key == readoutKey)
        return;

    readoutKey = key;
    rt60ValueWidth = rt60Text.isEmpty() ? 0.0f : juce::GlyphArrangement::getStringWidth (rt60Font(), rt60Text);

    if (readoutValid)
    {
        // Numerals tabular and bright, units proportional and dim, separators faint
        juce::AttributedString s;
        s.setWordWrap (juce::AttributedString::none);
        s.setJustification (juce::Justification::centredLeft);

        const auto numberFont = theme::mono (12.0f);
        const auto unitFont   = theme::ui (10.5f);
        const auto sep        = separator (true);

        const auto addValue = [&] (const juce::String& value, const juce::String& unit)
        {
            s.append (value, numberFont, theme::text);
            s.append (" " + unit, unitFont, theme::textDim);
            s.append (sep, unitFont, theme::textFaint);
        };

        addValue (delay, "ms");
        addValue (samples, "smp");
        addValue (distance, "m");
        addValue (peak, "dB");
        s.append ("polarity ", unitFont, theme::textDim);
        s.append (polarity, numberFont, theme::text);

        readoutLayout.createLayout (s, 2000.0f);

        setDescription ("Direct path " + delay + " ms, " + samples + " samples, " + distance + " m, peak "
                        + peak + " dB, polarity " + (analysis.inverted ? "inverted" : "positive")
                        + (rt60Text.isNotEmpty() ? ", RT60 " + rt60Text : juce::String()));
    }
    else
    {
        readoutLayout = juce::TextLayout();
        setDescription (hasPath ? "Path learning, no clear direct path yet" : "No path learned yet");
    }

    updateChipArea();
}

void PathView::updateChipArea()
{
    // 8 px pad + 7 px marker glyph + 6 px gap + text + 9 px pad
    const float w = std::ceil (readoutLayout.getWidth()) + 30.0f;
    chipArea = { (float) (getWidth() - kPad) - w, kChipY, w, kChipH };

    // Same head as the hairline marker, linking the chip to it
    const float gx = chipArea.getX() + 11.5f, gy = chipArea.getCentreY() - 2.5f;
    chipGlyph.clear();
    chipGlyph.addTriangle (gx - 3.5f, gy, gx + 3.5f, gy, gx, gy + 5.0f);
}

void PathView::layoutLegend()
{
    // Legend items flow right of the section label and are dropped (dual first) rather than
    // ever crowding the readout chip.
    const float cy = (float) sectionLabelArea.getCentreY();
    const float limit = readoutValid ? chipArea.getX() - 14.0f : (float) (getWidth() - kPad);
    float x = (float) sectionLabelArea.getX() + sectionLabelWidth + 16.0f;

    // +2 px slack everywhere below: drawText drops glyphs that do not fit their box
    const float refW = 14.0f + refLegendWidth + 2.0f;
    legend.showRefs = hasPath && irCount > 1 && x + 2.0f * (refW + 12.0f) <= limit;
    if (legend.showRefs)
    {
        legend.refL = { x, cy - 7.0f, refW, 14.0f };
        legend.refR = { x + refW + 12.0f, cy - 7.0f, refW, 14.0f };
        x += 2.0f * (refW + 12.0f);
    }

    const float rt60W = 14.0f + rt60LabelWidth + 5.0f + rt60ValueWidth + 2.0f;
    legend.showRt60 = rt60Text.isNotEmpty() && x + rt60W <= limit;
    if (legend.showRt60)
        legend.rt60 = { x, cy - 7.0f, rt60W, 14.0f };
}

void PathView::updateWarning()
{
    const bool condition = readoutValid && refActive && state != GoboTelemetry::State::noReference
                        && (analysis.startsBeforeWindow || analysis.unclear);
    const double now = juce::Time::getMillisecondCounterHiRes();

    if (condition != warnCondition)
    {
        warnCondition = condition;
        warnConditionSince = now;
    }

    const double held = now - warnConditionSince;
    bool show = warnCondition ? (warnShown || held >= kWarnShowMs)
                              : (warnShown && held < kWarnHideMs);

    if (! readoutValid)
        show = false;   // path gone (reset): nothing left to warn about

    if (show != warnShown)
    {
        warnShown = show;
        warningChip.setVisible (show);
    }
}

void PathView::updateHover()
{
    hoverText.clear();

    if (hoverX < 0.0f || ! hasPath || numPoints < 1)
        return;

    const float* xs = pointX.data();
    int p = (int) (std::lower_bound (xs, xs + numPoints, hoverX) - xs);
    if (p == numPoints || (p > 0 && hoverX - xs[p - 1] < xs[p] - hoverX))
        --p;

    const double t = timeForX (hoverX);
    const double metres = juce::jmax (0.0, t) * kMetresPerMs;

    const auto level = [this, p] (int c)
    {
        const auto i = (size_t) p;
        const float a = juce::jmax (std::abs (pointHi[(size_t) c][i]), std::abs (pointLo[(size_t) c][i]));
        return formatNumber (20.0 * std::log10 ((double) juce::jmax (a, 1.0e-6f)), 1) + " dB";
    };

    const auto sep = separator (false);
    hoverText = formatNumber (t, 2) + " ms" + sep + formatNumber (metres, metres < 10.0 ? 2 : 1) + " m" + sep;
    hoverText += irCount > 1 ? "L " + level (0) + sep + "R " + level (1) : level (0);
    hoverTextWidth = juce::GlyphArrangement::getStringWidth (hoverFont(), hoverText);
}

void PathView::updateEmptyText()
{
    const juce::String learnHint ("Press LEARN while only the bleed is playing (count-in, intro)");

    switch (state)
    {
        case GoboTelemetry::State::noReference:
            emptyPrimary   = "No reference on the sidechain";
            emptySecondary = "Send the bleed source (beat, click, other mic) to GOBO's sidechain input.";
            break;

        case GoboTelemetry::State::learning:
            emptyPrimary   = "Learning the path" + uchar (kEllipsis);
            emptySecondary = "Keep only the bleed playing until LEARN completes.";
            break;

        case GoboTelemetry::State::listening:
            emptyPrimary   = learnHint;
            emptySecondary = "The reference is below the gate right now.";
            break;

        case GoboTelemetry::State::guard:
        case GoboTelemetry::State::hold:
        case GoboTelemetry::State::localSource:
        case GoboTelemetry::State::tracking:
            emptyPrimary   = learnHint;
            emptySecondary = "GOBO maps the acoustic path from the reference to the mic.";
            break;
    }

    emptyBlockWidth = juce::jmax (juce::GlyphArrangement::getStringWidth (theme::ui (12.5f), emptyPrimary),
                                  juce::GlyphArrangement::getStringWidth (theme::ui (11.0f), emptySecondary)) + 32.0f;
}

//==============================================================================
void PathView::resized()
{
    const auto b = getLocalBounds();
    sectionLabelArea = { b.getX() + kPad + 2, b.getY() + 5, 120, 16 };

    const int left = b.getX() + kPad + kLeftAxisW, topEdge = b.getY() + kHeaderH + kTopAxisH;
    plotArea = { left, topEdge,
                 juce::jmax (0, b.getRight() - kPad - kRightAxisW - left),
                 juce::jmax (0, b.getBottom() - kBottomAxisH - topEdge) };

    const int chipW = juce::jmax (0, juce::jmin (warningChip.getPreferredWidth(), plotArea.getWidth() - 12));
    warningChip.setBounds (plotArea.getCentreX() - chipW / 2, plotArea.getY() + 7, chipW, 20);

    updateChipArea();
    layoutLegend();
    staticDirty = true;
    rebuildGeometry();
    updateHover();
}

void PathView::mouseMove (const juce::MouseEvent& e)
{
    const float x = plotArea.toFloat().contains (e.position) ? e.position.x : -1.0f;
    if (std::abs (x - hoverX) < 0.25f)
        return;

    hoverX = x;
    updateHover();
    repaint();
}

void PathView::mouseExit (const juce::MouseEvent&)
{
    if (hoverX < 0.0f)
        return;

    hoverX = -1.0f;
    updateHover();
    repaint();
}

juce::String PathView::getTooltip()
{
    // Explains the header readouts; the plot itself has the hover readout instead.
    const auto pos = getMouseXYRelative().toFloat();

    if (readoutValid && chipArea.contains (pos))
        return "Direct path (marked in the plot): delay from the reference to the mic including Ref offset, "
               "in ms and samples, approximate distance, level of the direct-path tap, and polarity.";

    if (legend.showRt60 && legend.rt60.contains (pos))
        return "Decay of the learned path (Schroeder integration, right axis). RT60 is extrapolated from the "
               + uchar (kMinus) + "5 to " + uchar (kMinus) + "25 dB slope.";

    if (legend.showRefs && (legend.refL.contains (pos) || legend.refR.contains (pos)))
        return "Dual reference: Ref L path filled, Ref R path dashed. The readout follows Ref L.";

    return {};
}

//==============================================================================
void PathView::renderStaticLayer()
{
    const int pw = juce::jmax (1, juce::roundToInt ((float) getWidth() * pixelScale));
    const int ph = juce::jmax (1, juce::roundToInt ((float) getHeight() * pixelScale));

    if (staticLayer.isNull() || staticLayer.getWidth() != pw || staticLayer.getHeight() != ph)
        staticLayer = juce::Image (juce::Image::ARGB, pw, ph, true);
    else
        staticLayer.clear (staticLayer.getBounds());

    juce::Graphics g (staticLayer);
    g.addTransform (juce::AffineTransform::scale (pixelScale));

    theme::drawPanel (g, getLocalBounds().toFloat());
    theme::drawSectionLabel (g, "Path", sectionLabelArea);

    const auto plot = plotArea.toFloat();
    g.setColour (theme::plotBg);
    g.fillRect (plot);

    // Horizontal grid at quarters: amplitude +full, +half, 0, -half, -full, which is also
    // 0, -15, -30, -45, -60 dB on the decay axis.
    for (int q = 1; q < 4; ++q)
    {
        g.setColour (q == 2 ? theme::hairline : theme::grid);
        g.fillRect (plot.getX(), gridY (q), plot.getWidth(), 1.0f);
    }

    if (axis.valid && plot.getWidth() > 0.0f)
    {
        const float xZero = xForTime (axis.tZero);
        const bool hasLookahead = xZero > plot.getX() + 0.5f;

        if (hasLookahead)
        {
            // Lookahead region (negative time): diagonal hatch, white at 8 %
            const auto region = plot.withRight (juce::jmin (xZero, plot.getRight()));
            juce::Graphics::ScopedSaveState saved (g);
            g.reduceClipRegion (region.getSmallestIntegerContainer());
            g.setColour (theme::text.withAlpha (0.08f));
            for (float d = -region.getHeight(); d < region.getWidth(); d += 6.0f)
                g.drawLine (region.getX() + d, region.getBottom(), region.getX() + d + region.getHeight(), region.getY(), 1.0f);
        }

        const double pxPerMs = (double) plot.getWidth() / (axis.t1 - axis.t0);

        // Bottom axis: time in ms, with vertical grid lines
        {
            const double step = niceStep ((double) kMinLabelSpacing / pxPerMs);
            const int decimals = decimalsFor (step);
            const float y = plot.getBottom() + 3.0f;
            LabelRow row (plot.getX() - 14.0f, plot.getRight() + 2.0f);
            g.setFont (axisFont());

            const auto first = (juce::int64) std::ceil (axis.t0 / step - 1.0e-9);
            for (auto k = first; k < first + 200 && (double) k * step <= axis.t1 + 1.0e-9; ++k)
            {
                const double t = (double) k * step;
                const float x = xForTime (t);

                if (std::abs (x - xZero) > 1.5f && x > plot.getX() + 1.5f && x < plot.getRight() - 1.5f)
                {
                    g.setColour (theme::grid);
                    g.fillRect (std::floor (x), plot.getY(), 1.0f, plot.getHeight());
                }

                const auto text = formatNumber (t, decimals);
                const float w = juce::GlyphArrangement::getStringWidth (axisFont(), text);
                float labelX = 0.0f;
                if (row.place (x, w, labelX))
                {
                    g.setColour (theme::textDim);
                    g.drawText (text, juce::Rectangle<float> (labelX, y, w + 2.0f, kLabelH), juce::Justification::centredLeft, false);
                }
            }

            g.setColour (theme::textFaint);
            g.setFont (axisTitleFont());
            g.drawText ("ms", juce::Rectangle<float> (plot.getRight() + 5.0f, y, (float) kRightAxisW, kLabelH),
                        juce::Justification::centredLeft, false);
        }

        // Zero lag: the boundary of the lookahead region
        if (hasLookahead && xZero < plot.getRight())
        {
            g.setColour (theme::lineStrong);
            g.fillRect (std::floor (xZero), plot.getY(), 1.0f, plot.getHeight());
        }

        // Top axis: approximate distance in metres (tick marks above the frame)
        {
            const auto title = uchar (kApprox) + " distance";
            const float titleW = juce::GlyphArrangement::getStringWidth (axisTitleFont(), title);
            const float titleX = (float) sectionLabelArea.getX();
            const float y = plot.getY() - 3.0f - kLabelH;

            g.setColour (theme::textFaint);
            g.setFont (axisTitleFont());
            g.drawText (title, juce::Rectangle<float> (titleX, y, titleW + 2.0f, kLabelH), juce::Justification::centredLeft, false);

            const double m0 = juce::jmax (0.0, axis.t0 * kMetresPerMs), m1 = axis.t1 * kMetresPerMs;
            if (m1 > m0)
            {
                const double step = niceStep ((double) kMinLabelSpacing / (pxPerMs / kMetresPerMs));
                const int decimals = decimalsFor (step);
                LabelRow row (titleX + titleW + 4.0f, plot.getRight() + 2.0f);
                g.setFont (axisFont());

                const auto first = (juce::int64) std::ceil (m0 / step - 1.0e-9);
                for (auto k = first; k < first + 200 && (double) k * step <= m1 + 1.0e-9; ++k)
                {
                    const double m = (double) k * step;
                    const float x = xForTime (m / kMetresPerMs);

                    g.setColour (theme::lineStrong);
                    g.fillRect (std::floor (x), plot.getY() - 3.0f, 1.0f, 3.0f);

                    const auto text = formatNumber (m, decimals) + " m";
                    const float w = juce::GlyphArrangement::getStringWidth (axisFont(), text);
                    float labelX = 0.0f;
                    if (row.place (x, w, labelX))
                    {
                        g.setColour (theme::textDim);
                        g.drawText (text, juce::Rectangle<float> (labelX, y, w + 2.0f, kLabelH), juce::Justification::centredLeft, false);
                    }
                }
            }
        }

        // Right axis: Schroeder decay, 0 .. -60 dB (tinted like the curve it belongs to)
        {
            const float x = plot.getRight() + 5.0f, w = (float) kRightAxisW - 4.0f;
            g.setColour (theme::cyan.withAlpha (0.65f));
            g.setFont (axisFont());
            for (int q = 0; q <= 4; ++q)
                g.drawText (q == 0 ? juce::String ("0") : formatNumber (-15.0 * q, 0),
                            juce::Rectangle<float> (x, axisLabelTop (q), w, kLabelH), juce::Justification::centredLeft, false);

            g.setFont (axisTitleFont());
            g.drawText ("dB", juce::Rectangle<float> (x, plot.getY() - 3.0f - kLabelH, w, kLabelH),
                        juce::Justification::centredLeft, false);
        }
    }

    g.setColour (theme::hairline);
    g.drawRect (plot, 1.0f);
}

//==============================================================================
void PathView::paint (juce::Graphics& g)
{
    if (getWidth() <= 0 || getHeight() <= 0)
        return;

    // The editor scales the whole canvas: keep the cached layer and the envelope resolution
    // matched to physical pixels.
    const float scale = juce::jlimit (0.5f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (std::abs (scale - pixelScale) > 0.01f)
    {
        pixelScale = scale;
        staticDirty = true;
        rebuildGeometry();
        updateHover();
    }

    if (staticDirty)
    {
        renderStaticLayer();
        staticDirty = false;
    }

    g.setOpacity (1.0f);
    g.drawImageTransformed (staticLayer, juce::AffineTransform::scale (1.0f / pixelScale));

    if (! hasPath)
    {
        paintEmptyState (g);
        return;
    }

    paintLeftAxis (g);

    {
        juce::Graphics::ScopedSaveState saved (g);
        g.reduceClipRegion (plotArea);

        // Direct-path hairline goes behind the waveform so it never hides the spike it marks
        if (readoutValid)
        {
            g.setColour (theme::text.withAlpha (0.5f));
            g.fillRect (markerX - 0.5f, (float) plotArea.getY(), 1.0f, (float) plotArea.getHeight());
        }

        g.setColour (theme::amber.withAlpha (0.85f));
        g.fillPath (positiveFill);
        g.setColour (theme::amber.withAlpha (0.55f));
        g.fillPath (negativeFill);

        if (irCount > 1)
        {
            // lighter amber so the outline stays legible where it crosses the Ref L fill
            g.setColour (theme::amber.brighter (0.6f));
            g.fillPath (dualDashes);
        }

        if (readoutValid)
        {
            g.setColour (theme::cyan);
            g.fillPath (schroederStroke);
            g.setColour (theme::text);
            g.fillPath (markerHead);
        }

        paintHover (g);
    }

    paintHeader (g);
}

void PathView::paintEmptyState (juce::Graphics& g) const
{
    const auto r = plotArea.toFloat().reduced (12.0f, 0.0f);
    const float cy = r.getCentreY();

    // Quiet backing so the grid stops short of the message
    g.setColour (theme::plotBg);
    g.fillRoundedRectangle (juce::Rectangle<float> (juce::jmin (emptyBlockWidth, r.getWidth()), 48.0f).withCentre ({ r.getCentreX(), cy }), 4.0f);

    g.setColour (theme::textDim);
    g.setFont (theme::ui (12.5f));
    g.drawText (emptyPrimary, juce::Rectangle<float> (r.getX(), cy - 18.0f, r.getWidth(), 18.0f), juce::Justification::centred, true);

    g.setColour (theme::textFaint);
    g.setFont (theme::ui (11.0f));
    g.drawText (emptySecondary, juce::Rectangle<float> (r.getX(), cy + 2.0f, r.getWidth(), 16.0f), juce::Justification::centred, true);
}

void PathView::paintLeftAxis (juce::Graphics& g) const
{
    if (! (ampScale > 0.0f))
        return;

    // Tinted like the waveform it measures
    const float right = (float) plotArea.getX() - 5.0f, w = (float) kLeftAxisW - 4.0f;
    g.setColour (theme::amber.withAlpha (0.7f));
    g.setFont (axisFont());
    for (int q = 0; q <= 4; ++q)
        g.drawText (ampLabels[(size_t) q], juce::Rectangle<float> (right - w, axisLabelTop (q), w, kLabelH),
                    juce::Justification::centredRight, false);

    if (ampExponent.isNotEmpty())
    {
        // Shared factor "x10^k" in the bottom-left corner, exponent raised
        const float y = (float) plotArea.getBottom() + 3.0f;
        const float expX = right - ampExponentWidth;
        const float baseX = expX - 0.5f - ampFactorWidth;

        g.setFont (axisTitleFont());
        g.drawText (uchar (kTimes) + "10", juce::Rectangle<float> (baseX, y, ampFactorWidth + 2.0f, kLabelH),
                    juce::Justification::centredLeft, false);
        g.setFont (theme::mono (7.5f));
        g.drawText (ampExponent, juce::Rectangle<float> (expX, y - 4.0f, ampExponentWidth + 2.0f, kLabelH),
                    juce::Justification::centredLeft, false);
    }
}

void PathView::paintHeader (juce::Graphics& g) const
{
    const auto legendText = [&g] (const juce::String& text, juce::Rectangle<float> item, float offset)
    {
        g.drawText (text, item.withTrimmedLeft (offset), juce::Justification::centredLeft, false);
    };

    // Dual mode: which trace is which
    if (legend.showRefs)
    {
        const float cy = legend.refL.getCentreY();
        g.setFont (legendFont());

        g.setColour (theme::amber.withAlpha (0.85f));
        g.fillRect (legend.refL.getX(), cy - 3.0f, 10.0f, 6.0f);
        g.setColour (theme::textDim);
        legendText ("Ref L", legend.refL, 14.0f);

        g.setColour (theme::amber.brighter (0.6f));
        for (int d = 0; d < 3; ++d)
            g.fillRect (legend.refR.getX() + 4.0f * (float) d, cy - 0.5f, 2.5f, 1.0f);
        g.setColour (theme::textDim);
        legendText ("Ref R", legend.refR, 14.0f);
    }

    // Schroeder decay legend with RT60
    if (legend.showRt60)
    {
        g.setColour (theme::cyan);
        g.fillRect (legend.rt60.getX(), legend.rt60.getCentreY() - 0.5f, 10.0f, 1.0f);
        g.setColour (theme::textDim);
        g.setFont (legendFont());
        legendText ("RT60", legend.rt60, 14.0f);
        g.setColour (theme::cyan);
        g.setFont (rt60Font());
        legendText (rt60Text, legend.rt60, 14.0f + rt60LabelWidth + 5.0f);
    }

    // Direct-path readout chip
    if (readoutValid)
    {
        g.setColour (theme::raised);
        g.fillRoundedRectangle (chipArea, 4.0f);
        g.setColour (theme::hairline);
        g.drawRoundedRectangle (chipArea.reduced (0.5f), 4.0f, 1.0f);
        g.setColour (theme::text);
        g.fillPath (chipGlyph);
        readoutLayout.draw (g, chipArea.withTrimmedLeft (21.0f).withTrimmedRight (9.0f));
    }
}

void PathView::paintHover (juce::Graphics& g) const
{
    if (hoverText.isEmpty())
        return;

    g.setColour (theme::textDim.withAlpha (0.6f));
    g.fillRect (hoverX - 0.5f, (float) plotArea.getY(), 1.0f, (float) plotArea.getHeight());

    // Readout box at the bottom of the plot, flipping to the left near the right edge
    const float w = hoverTextWidth + 14.0f, h = 16.0f;   // 6 px padding each side + 2 px slack
    float x = hoverX + 6.0f;
    if (x + w > (float) plotArea.getRight() - 2.0f)
        x = juce::jmax ((float) plotArea.getX() + 2.0f, hoverX - 6.0f - w);

    const juce::Rectangle<float> box (x, (float) plotArea.getBottom() - h - 5.0f, w, h);
    g.setColour (theme::raised.withAlpha (0.94f));
    g.fillRoundedRectangle (box, 3.0f);
    g.setColour (theme::hairline);
    g.drawRoundedRectangle (box.reduced (0.5f), 3.0f, 1.0f);
    g.setColour (theme::text);
    g.setFont (hoverFont());
    g.drawText (hoverText, box.reduced (6.0f, 0.0f), juce::Justification::centredLeft, false);
}
