#include "MagicKnob.h"
#include "Theme.h"
#include "../dsp/Flavours.h"

namespace
{
    constexpr float kPi     = juce::MathConstants<float>::pi;
    constexpr float kTwoPi  = juce::MathConstants<float>::twoPi;
    constexpr float kHalfPi = juce::MathConstants<float>::halfPi;

    // geometry (design units)
    constexpr float kStartAngle = -0.75f * kPi;    // 7:30, angles are clockwise from 12 o'clock
    constexpr float kSweep      = 1.5f * kPi;      // 270 degrees
    constexpr float kTrackR     = 120.0f;          // track centre line (ring ~248 units across)
    constexpr float kTrackW     = 8.0f;
    constexpr float kDiscR      = 100.0f;
    constexpr float kOrbitR     = 108.0f;          // tempo dots run between disc and track
    constexpr float kAuraBase   = 128.5f;          // aura starts just outside the ring
    constexpr float kAuraExtent = 36.0f;
    constexpr float kRippleA    = 6.0f, kRippleB = 12.0f;
    constexpr float kAuraMax    = 177.0f;
    constexpr float kGrabRadius = kTrackR + 18.0f;

    // interaction
    constexpr float kDragPixelsFullRange = 260.0f;
    constexpr float kFine = 0.15f;

    const char* const kMagicID   = "MAGIC";
    const char* const kFlavourID = "FLAVOUR";

    float smoothstep (float e0, float e1, float x) noexcept
    {
        const float t = juce::jlimit (0.0f, 1.0f, (x - e0) / (e1 - e0));
        return t * t * (3.0f - 2.0f * t);
    }

    float onePole (float dt, float tau) noexcept   { return 1.0f - std::exp (-dt / tau); }

    float wrapPi (float a) noexcept
    {
        while (a > kPi)  a -= kTwoPi;
        while (a < -kPi) a += kTwoPi;
        return a;
    }

    int colourDistance (juce::Colour a, juce::Colour b) noexcept
    {
        return std::abs ((int) a.getRed()   - (int) b.getRed())
             + std::abs ((int) a.getGreen() - (int) b.getGreen())
             + std::abs ((int) a.getBlue()  - (int) b.getBlue())
             + std::abs ((int) a.getAlpha() - (int) b.getAlpha());
    }

    /** A light-weight face for the big number, from the first family that has one; else the default sans. */
    juce::Font makeLightFont (float height)
    {
        static const std::pair<juce::String, juce::String> face = []
        {
            const auto families = juce::Font::findAllTypefaceNames();
            for (const char* name : { "Inter", "Inter Display", "SF Pro Display", "Helvetica Neue", "Segoe UI",
                                      "Avenir Next", "Roboto", "Open Sans", "Source Sans Pro", "Noto Sans" })
            {
                if (! families.contains (name))
                    continue;

                const auto styles = juce::Font::findAllTypefaceStyles (name);
                for (const char* style : { "Light", "Extra Light", "ExtraLight", "Thin" })
                    if (styles.contains (style))
                        return std::make_pair (juce::String (name), juce::String (style));
            }
            return std::make_pair (juce::String(), juce::String());
        }();

        if (face.first.isEmpty())
            return Theme::font (height);

        return juce::Font (juce::FontOptions (face.first, face.second, height));
    }

    /** Lays out a single line centred on (cx, y): vertically on the ink centre, or on the baseline. */
    void layoutLine (juce::GlyphArrangement& ga, const juce::Font& font, const juce::String& text,
                     float cx, float y, bool centreOnInk)
    {
        ga.clear();
        ga.addLineOfText (font, text, 0.0f, 0.0f);
        juce::Path ink;
        ga.createPath (ink);
        const auto b = ink.getBounds();
        ga.moveRangeOfGlyphs (0, -1, cx - b.getCentreX(), centreOnInk ? y - b.getCentreY() : y);
    }

    /** In-place circular binomial (1 4 6 4 1) smoothing. */
    template <size_t N>
    void smoothCircular (std::array<float, N>& x, std::array<float, N>& tmp) noexcept
    {
        constexpr int n = (int) N;
        for (int k = 0; k < n; ++k)
        {
            const auto at = [&x] (int i) { return x[(size_t) ((i + n) % n)]; };
            tmp[(size_t) k] = (at (k - 2) + 4.0f * at (k - 1) + 6.0f * at (k) + 4.0f * at (k + 1) + at (k + 2)) * (1.0f / 16.0f);
        }
        x = tmp;
    }
}

//==============================================================================
class MagicKnob::ValueInterface : public juce::AccessibilityValueInterface
{
public:
    explicit ValueInterface (MagicKnob& k) : knob (k) {}

    bool isReadOnly() const override                          { return knob.attachment == nullptr; }
    double getCurrentValue() const override                   { return (double) knob.value * 100.0; }
    juce::String getCurrentValueAsString() const override     { return juce::String (juce::roundToInt (knob.value * 100.0f)) + " %"; }
    void setValue (double v) override                         { knob.setValueFromAccessibility ((float) (v / 100.0)); }
    void setValueAsString (const juce::String& s) override    { setValue (s.retainCharacters ("0123456789.-").getDoubleValue()); }
    AccessibleValueRange getRange() const override            { return { { 0.0, 100.0 }, 1.0 }; }

private:
    MagicKnob& knob;
};

//==============================================================================
MagicKnob::MagicKnob (juce::AudioProcessorValueTreeState& state)
    : apvts (state)
{
    setOpaque (false);
    setWantsKeyboardFocus (true);
    setMouseClickGrabsKeyboardFocus (true);
    setTitle ("Magic");
    setDescription ("The one knob: how much of the selected flavour you hear.");
    setHelpText ("Drag up or down, or turn the ring. Hold Shift for fine moves. Double-click to reset.");
    setTooltip ("MAGIC - turn it up for more of the selected flavour.\n"
                "Drag up/down or around the ring. Hold Shift for fine moves, double-click to reset.");

    for (int k = 0; k < kAuraPoints; ++k)
    {
        const float a = kTwoPi * (float) k / (float) kAuraPoints;
        unitX[(size_t) k] = std::sin (a);
        unitY[(size_t) k] = -std::cos (a);
    }

    // gradients are mutated in place every frame (no allocation in paint)
    for (auto* grad : { &arcGradient, &headGlow, &trailGradient })
    {
        grad->addColour (0.0, juce::Colours::white);
        grad->addColour (1.0, juce::Colours::white);
    }
    headGlow.isRadial = true;

    numberFont  = makeLightFont (60.0f);
    captionFont = Theme::font (9.5f, true).withExtraKerningFactor (0.32f);
    nameFont    = Theme::font (13.0f, true).withExtraKerningFactor (0.02f);
    taglineFont = Theme::font (10.5f);

    for (auto* p : { &auraPath, &auraFill, &rippleA, &rippleB })
        p->preallocateSpace (kAuraPoints * 5 + 32);

    magicParam = apvts.getParameter (kMagicID);
    flavourValue = apvts.getRawParameterValue (kFlavourID);
    jassert (magicParam != nullptr && flavourValue != nullptr);

    if (magicParam != nullptr)
    {
        value = magicParam->convertFrom0to1 (magicParam->getValue());
        attachment = std::make_unique<juce::ParameterAttachment> (*magicParam,
                                                                  [this] (float v) { parameterChanged (v); },
                                                                  apvts.undoManager);
        attachment->sendInitialUpdate();
    }

    setSize (kWidth, kHeight);
}

MagicKnob::~MagicKnob()
{
    stopTimer();
    if (gestureActive && attachment != nullptr)
        attachment->endGesture();
}

//==============================================================================
// parameter plumbing

void MagicKnob::parameterChanged (float newValue)
{
    const float v = juce::jlimit (0.0f, 1.0f, newValue);
    if (std::abs (v - value) < 1.0e-6f && shownNumber >= 0)
        return;

    value = v;
    rebuildText();
    repaintKnob (kTrackR + 40.0f);

    if (auto* h = getAccessibilityHandler())
        h->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
}

void MagicKnob::beginEdit()
{
    if (! gestureActive && attachment != nullptr)
    {
        attachment->beginGesture();
        gestureActive = true;
    }
}

void MagicKnob::applyEdit (float newValue)
{
    if (attachment != nullptr)
        attachment->setValueAsPartOfGesture (juce::jlimit (0.0f, 1.0f, newValue));
}

void MagicKnob::endEdit()
{
    if (gestureActive && attachment != nullptr)
        attachment->endGesture();
    gestureActive = false;
}

void MagicKnob::nudge (float amount, bool absolute)
{
    if (attachment == nullptr || dragMode != DragMode::none)
        return;

    if (! transientGesture)
    {
        beginEdit();
        transientGesture = true;
        dragValue = value;
    }

    dragValue = juce::jlimit (0.0f, 1.0f, absolute ? amount : dragValue + amount);
    applyEdit (dragValue);
    startTimer (450);   // wheel / key bursts become one gesture (one undo step)
}

void MagicKnob::timerCallback()
{
    stopTimer();
    if (transientGesture)
    {
        transientGesture = false;
        endEdit();
    }
}

void MagicKnob::setValueFromAccessibility (float newValue)
{
    if (attachment != nullptr)
        attachment->setValueAsCompleteGesture (juce::jlimit (0.0f, 1.0f, newValue));
}

float MagicKnob::defaultValue() const
{
    return magicParam != nullptr ? magicParam->convertFrom0to1 (magicParam->getDefaultValue()) : 0.4f;
}

float MagicKnob::fineFactor (const juce::ModifierKeys& mods) const noexcept
{
    return (mods.isShiftDown() || mods.isCtrlDown() || mods.isCommandDown()) ? kFine : 1.0f;
}

//==============================================================================
// geometry

juce::Point<float> MagicKnob::pointOnCircle (float radius, float angle) const noexcept
{
    return { centre.x + radius * std::sin (angle), centre.y - radius * std::cos (angle) };
}

float MagicKnob::angleOf (juce::Point<float> p) const noexcept
{
    return std::atan2 (p.x - centre.x, centre.y - p.y);
}

juce::Rectangle<float> MagicKnob::squareAround (float radius) const noexcept
{
    return { centre.x - radius, centre.y - radius, 2.0f * radius, 2.0f * radius };
}

void MagicKnob::resized()
{
    centre = getLocalBounds().toFloat().getCentre();

    trackPath.clear();
    trackPath.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, kStartAngle, kStartAngle + kSweep, true);

    layoutLine (captionText, captionFont, "MAGIC", centre.x, centre.y - 43.0f, true);
    shownNumber = shownFlavour = -1;
    rebuildText();

    cacheScale = 0.0f;   // forces the cached layers to be rebuilt
}

bool MagicKnob::hitTest (int x, int y)
{
    return juce::Point<float> ((float) x, (float) y).getDistanceFrom (centre) <= kGrabRadius;
}

//==============================================================================
// mouse + keyboard

void MagicKnob::mouseDown (const juce::MouseEvent& e)
{
    if (transientGesture)
    {
        stopTimer();
        transientGesture = false;
        endEdit();
    }

    if (e.mods.isPopupMenu() || attachment == nullptr)
    {
        dragMode = DragMode::none;
        return;
    }

    // Grab the ring and turn it, or drag anywhere on the cap like a fader.
    dragMode = e.position.getDistanceFrom (centre) > kDiscR + 3.0f ? DragMode::circular : DragMode::linear;
    dragValue = value;
    lastAngle = angleOf (e.position);
    lastScreenPos = e.source.getScreenPosition();
}

void MagicKnob::mouseDrag (const juce::MouseEvent& e)
{
    if (dragMode == DragMode::none)
        return;

    float delta = 0.0f;

    if (dragMode == DragMode::circular)
    {
        const float a = angleOf (e.position);
        if (e.position.getDistanceFrom (centre) > 24.0f)     // the angle is meaningless near the centre
            delta = wrapPi (a - lastAngle) / kSweep;
        lastAngle = a;
    }
    else
    {
        // screen pixels, so the feel is the same at every editor size
        const auto sp = e.source.getScreenPosition();
        const auto d = sp - lastScreenPos;
        delta = (d.x - d.y) / kDragPixelsFullRange;
    }

    lastScreenPos = e.source.getScreenPosition();

    if (std::abs (delta) < 1.0e-7f)
        return;

    beginEdit();
    dragValue = juce::jlimit (0.0f, 1.0f, dragValue + delta * fineFactor (e.mods));
    applyEdit (dragValue);
}

void MagicKnob::mouseUp (const juce::MouseEvent&)
{
    endEdit();
    dragMode = DragMode::none;
}

void MagicKnob::mouseDoubleClick (const juce::MouseEvent& e)
{
    if (attachment == nullptr || e.mods.isPopupMenu())
        return;

    endEdit();
    attachment->setValueAsCompleteGesture (defaultValue());
}

void MagicKnob::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    if (wheel.isInertial)
        return;

    float d = std::abs (wheel.deltaX) > std::abs (wheel.deltaY) ? -wheel.deltaX : wheel.deltaY;
    if (wheel.isReversed)
        d = -d;

    nudge (d * 0.3f * fineFactor (e.mods));
}

bool MagicKnob::keyPressed (const juce::KeyPress& key)
{
    const float step = fineFactor (key.getModifiers()) < 1.0f ? 0.002f : 0.01f;
    const int code = key.getKeyCode();

    if (code == juce::KeyPress::upKey || code == juce::KeyPress::rightKey)          nudge (step);
    else if (code == juce::KeyPress::downKey || code == juce::KeyPress::leftKey)    nudge (-step);
    else if (code == juce::KeyPress::pageUpKey)                                     nudge (0.1f);
    else if (code == juce::KeyPress::pageDownKey)                                   nudge (-0.1f);
    else if (code == juce::KeyPress::homeKey)                                       nudge (0.0f, true);
    else if (code == juce::KeyPress::endKey)                                        nudge (1.0f, true);
    else return false;

    return true;
}

void MagicKnob::focusGained (FocusChangeType cause)
{
    showFocusRing = (cause == focusChangedByTabKey);
    repaintKnob (kTrackR + 14.0f);
}

void MagicKnob::focusLost (FocusChangeType)
{
    showFocusRing = false;
    repaintKnob (kTrackR + 14.0f);
}

std::unique_ptr<juce::AccessibilityHandler> MagicKnob::createAccessibilityHandler()
{
    std::unique_ptr<juce::AccessibilityValueInterface> valueInterface = std::make_unique<ValueInterface> (*this);
    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::slider,
                                                         juce::AccessibilityActions {},
                                                         juce::AccessibilityHandler::Interfaces { std::move (valueInterface) });
}

//==============================================================================
// feeding

void MagicKnob::setAccent (juce::Colour newPrimary, juce::Colour newSecondary)
{
    if (colourDistance (newPrimary, primary) + colourDistance (newSecondary, secondary) < 2)
        return;

    primary = newPrimary;
    secondary = newSecondary;
    repaintKnob (juce::jmax (kAuraBase + auraMaxOffset + kRippleB + 4.0f, kTrackR + 40.0f));
}

void MagicKnob::setVisuals (const charm::CharmTelemetry& t, const float* wet, const float* /*dry*/, int n)
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    float dt = lastFrameMs > 0.0 ? (float) ((now - lastFrameMs) * 0.001) : (1.0f / 60.0f);
    lastFrameMs = now;
    dt = juce::jlimit (1.0f / 240.0f, 0.1f, dt);

    if (wet == nullptr)
        n = 0;
    n = juce::jmax (0, n);

    // the flavour name follows the parameter (immediate, even when audio is not running)
    if (flavourValue != nullptr)
    {
        const int f = juce::jlimit (0, (int) charm::numFlavours - 1, juce::roundToInt (flavourValue->load()));
        if (f != shownFlavour)
        {
            rebuildText();
            repaintKnob (kDiscR);
        }
    }

    // engagement: everything alive fades out towards MAGIC 0
    const float presenceTarget = smoothstep (0.0f, 0.06f, value);
    presence += (presenceTarget - presence) * onePole (dt, 0.12f);
    if (presenceTarget <= 0.0f && presence < 1.0e-3f)
        presence = 0.0f;

    // wet energy (smoothed RMS, fast attack / slow release)
    double sumSq = 0.0;
    for (int i = 0; i < n; ++i)
        sumSq += (double) wet[i] * (double) wet[i];
    const float rms = n > 0 ? (float) std::sqrt (sumSq / (double) n) : 0.0f;
    const float db = juce::Decibels::gainToDecibels (rms, -100.0f);
    const float energyTarget = juce::jlimit (0.0f, 1.0f, (db + 54.0f) / 48.0f);
    energy += (energyTarget - energy) * onePole (dt, energyTarget > energy ? 0.05f : 0.4f);

    activity   += (juce::jlimit (0.0f, 1.0f, juce::jmax (t.echo, t.space)) - activity) * onePole (dt, 0.25f);
    echoAmount += (juce::jlimit (0.0f, 1.0f, t.echo) - echoAmount) * onePole (dt, 0.25f);

    const float throwTarget = juce::jlimit (0.0f, 1.0f, t.throwAmount);
    throwLevel += (throwTarget - throwLevel) * onePole (dt, throwTarget > throwLevel ? 0.03f : 0.35f);
    if (throwTarget <= 0.0f && throwLevel < 2.0e-3f)
        throwLevel = 0.0f;

    rotation = std::fmod (rotation + dt * 0.16f, kTwoPi);

    updateAura (t, wet, n, dt);

    // beat-locked orbit: unwrap the per-beat phase and follow it with a short glide
    {
        const float raw = juce::jlimit (0.0f, 1.0f, t.motionPhase);
        if (! phaseInitialised)
        {
            lastRawPhase = raw;
            beatsUnwrapped = beatsShown = raw;
            phaseInitialised = true;
        }
        float d = raw - lastRawPhase;
        if (d < -0.5f) d += 1.0f;
        if (d >  0.5f) d -= 1.0f;
        lastRawPhase = raw;
        beatsUnwrapped += d;
        beatsShown += (beatsUnwrapped - beatsShown) * onePole (dt, 0.025f);

        if (beatsUnwrapped > 4096.0f)   // keep the floats precise
        {
            beatsUnwrapped -= 4096.0f;
            beatsShown -= 4096.0f;
        }
    }

    const float dotsTarget = smoothstep (0.02f, 0.07f, value) * (0.45f + 0.55f * juce::jlimit (0.0f, 1.0f, t.motion));
    dotsAlpha += (dotsTarget - dotsAlpha) * onePole (dt, 0.15f);
    if (dotsTarget <= 0.0f && dotsAlpha < 2.0e-3f)
        dotsAlpha = 0.0f;

    bloomLevel = presence * (0.30f + 0.70f * energy) * (0.55f + 0.45f * value);

    // repaint only what changed
    const bool auraVisible = presence > 0.0f && auraMaxOffset > 0.05f;
    float radius = auraVisible ? kAuraBase + auraMaxOffset + (rippleAlphaA > 0.002f ? kRippleB : 0.0f) + 3.0f : 0.0f;
    const float dirtyRadius = juce::jmax (radius, lastDirtyRadius);
    lastDirtyRadius = radius;

    bool needed = dirtyRadius > 0.0f;
    needed = needed || std::abs (bloomLevel - paintedBloom) > 0.004f;
    needed = needed || std::abs (throwLevel - paintedThrow) > 0.003f;
    needed = needed || std::abs (dotsAlpha - paintedDots) > 0.004f;
    needed = needed || (dotsAlpha > 0.003f && std::abs (beatsShown - paintedBeats) > 0.0015f);

    if (needed)
        repaintKnob (juce::jmax (dirtyRadius, kTrackR + 40.0f));
}

void MagicKnob::updateAura (const charm::CharmTelemetry& t, const float* wet, int n, float dt)
{
    // 1. peak magnitude per angular bin; the window starts on a rising zero crossing so that
    //    periodic material draws a steady shape instead of a strobing one
    if (n >= 2 * kAuraPoints)
    {
        const int skipMax = n / 4;
        int start = 0;
        for (int i = 1; i < skipMax; ++i)
            if (wet[i - 1] <= 0.0f && wet[i] > 0.0f) { start = i; break; }

        const int len = n - skipMax;
        for (int k = 0; k < kAuraPoints; ++k)
        {
            const int a = start + (k * len) / kAuraPoints;
            const int b = juce::jmax (a + 1, start + ((k + 1) * len) / kAuraPoints);
            float m = 0.0f;
            for (int i = a; i < b; ++i)
                m = juce::jmax (m, std::abs (wet[i]));
            auraRaw[(size_t) k] = m;
        }
    }
    else if (n > 0)
    {
        for (int k = 0; k < kAuraPoints; ++k)
            auraRaw[(size_t) k] = std::abs (wet[(k * n) / kAuraPoints]);
    }
    else
    {
        auraRaw.fill (0.0f);
    }

    // 2. normalise to a slowly decaying peak (shape), smooth across angle
    float framePeak = 0.0f;
    for (auto v : auraRaw)
        framePeak = juce::jmax (framePeak, std::isfinite (v) ? v : 0.0f);
    peakTrack = juce::jmax (framePeak, peakTrack * std::exp (-dt / 1.2f));
    const float norm = 1.0f / juce::jmax (peakTrack, 1.0e-4f);

    for (size_t k = 0; k < (size_t) kAuraPoints; ++k)
        scratchA[k] = std::isfinite (auraRaw[k]) ? juce::jmin (1.0f, auraRaw[k] * norm) : 0.0f;

    for (int pass = 0; pass < 3; ++pass)
        smoothCircular (scratchA, auraRaw);

    // 3. smooth over time: liquid, not jittery
    const float a = onePole (dt, 0.09f);
    for (size_t k = 0; k < (size_t) kAuraPoints; ++k)
        auraShape[k] += (scratchA[k] - auraShape[k]) * a;

    // 4. size: signal energy x echo/space activity x MAGIC, swelling on THROW
    const float sizeTarget = presence * energy * (0.35f + 0.65f * activity) * (0.55f + 0.45f * value)
                           * (1.0f + 0.6f * throwLevel);
    auraSize += (sizeTarget - auraSize) * onePole (dt, 0.12f);
    if (sizeTarget <= 0.0f && auraSize < 1.0e-4f)
        auraSize = 0.0f;

    const float extent = kAuraExtent * juce::jlimit (0.0f, 1.0f, auraSize);
    float maxOffset = 0.0f;
    for (size_t k = 0; k < (size_t) kAuraPoints; ++k)
    {
        auraOffsets[k] = extent * (0.15f + 0.85f * auraShape[k]);
        maxOffset = juce::jmax (maxOffset, auraOffsets[k]);
    }
    auraMaxOffset = maxOffset;

    // 5. history: the ripples are the aura as it was one (and two) echo repeats ago
    auraHistory[(size_t) historyHead] = auraOffsets;
    historyHead = (historyHead + 1) % kHistory;

    const float echoSeconds = 0.001f * juce::jmax (t.echoMsL, t.echoMsR);
    const float framesTarget = juce::jlimit (6.0f, (float) (kHistory / 2 - 1), echoSeconds > 0.0f ? echoSeconds / dt : 22.0f);
    rippleDelayFrames += (framesTarget - rippleDelayFrames) * 0.1f;

    const float rippleVisibility = presence * echoAmount * smoothstep (0.5f, 6.0f, maxOffset);
    rippleAlphaA = 0.42f * rippleVisibility;
    rippleAlphaB = 0.20f * rippleVisibility;

    // 6. contours (design units, rotation is applied when drawing)
    if (presence > 0.0f && maxOffset > 0.05f)
    {
        buildContour (auraPath, auraOffsets.data(), kAuraBase, kAuraMax);
        buildContour (auraFill, auraOffsets.data(), kAuraBase, kAuraMax);
        auraFill.setUsingNonZeroWinding (false);
        auraFill.addEllipse (squareAround (kAuraBase - 0.5f));   // even-odd hole: never tint under the ring

        if (rippleAlphaA > 0.002f)
        {
            const int dA = juce::roundToInt (rippleDelayFrames);
            const int dB = juce::jmin (kHistory - 1, 2 * dA);
            const auto& snapA = auraHistory[(size_t) ((historyHead - 1 - dA + 2 * kHistory) % kHistory)];
            const auto& snapB = auraHistory[(size_t) ((historyHead - 1 - dB + 2 * kHistory) % kHistory)];
            buildContour (rippleA, snapA.data(), kAuraBase + kRippleA, kAuraMax);
            buildContour (rippleB, snapB.data(), kAuraBase + kRippleB, kAuraMax);
        }
    }
}

void MagicKnob::buildContour (juce::Path& path, const float* offsets, float baseRadius, float maxRadius) const
{
    path.clear();
    const auto pointAt = [&] (int k)
    {
        const auto i = (size_t) ((k + kAuraPoints) % kAuraPoints);
        const float r = juce::jmin (baseRadius + offsets[i], maxRadius);
        return juce::Point<float> (centre.x + unitX[i] * r, centre.y + unitY[i] * r);
    };

    // quadratic through the midpoints: a smooth closed curve with no corners
    auto prev = pointAt (0);
    path.startNewSubPath ((pointAt (-1) + prev) * 0.5f);
    for (int k = 0; k < kAuraPoints; ++k)
    {
        const auto next = pointAt (k + 1);
        path.quadraticTo (prev, (prev + next) * 0.5f);
        prev = next;
    }
    path.closeSubPath();
}

void MagicKnob::repaintKnob (float radius)
{
    repaint (squareAround (radius).getSmallestIntegerContainer().getIntersection (getLocalBounds()));
}

//==============================================================================
// text

void MagicKnob::rebuildText()
{
    const int number = juce::roundToInt (value * 100.0f);
    if (number != shownNumber)
    {
        shownNumber = number;
        layoutLine (numberText, numberFont, juce::String (number), centre.x, centre.y - 5.0f, true);
    }

    const int f = flavourValue != nullptr
                    ? juce::jlimit (0, (int) charm::numFlavours - 1, juce::roundToInt (flavourValue->load()))
                    : 0;
    if (f != shownFlavour)
    {
        shownFlavour = f;
        layoutLine (nameText, nameFont, charm::flavourName (f), centre.x, centre.y + 39.0f, false);

        taglineText.clear();
        taglineText.addFittedText (taglineFont, charm::flavourTagline (f),
                                   centre.x - 66.0f, centre.y + 47.0f, 132.0f, 30.0f,
                                   juce::Justification::centredTop, 2, 1.0f);
    }
}

//==============================================================================
// cached layers (rendered at the physical pixel scale)

void MagicKnob::renderDiscCache (float scale)
{
    const float extent = kTrackR + kTrackW * 0.5f + 8.0f;
    const int w = juce::jmax (1, (int) std::ceil (2.0f * extent * scale));
    discArea = squareAround (extent).withSize ((float) w / scale, (float) w / scale);
    discImage = juce::Image (juce::Image::ARGB, w, w, true);

    juce::Graphics ig (discImage);
    const auto toPx = juce::AffineTransform::translation (-discArea.getX(), -discArea.getY()).scaled (scale);

    // a soft dark channel the track sits in
    scratch.clear();
    scratch.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, kStartAngle, kStartAngle + kSweep, true);
    ig.setColour (juce::Colours::black.withAlpha (0.55f));
    ig.strokePath (scratch, juce::PathStrokeType (kTrackW + 3.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded), toPx);

    // disc drop shadow, blurred at full resolution
    juce::Path disc;
    disc.addEllipse (squareAround (kDiscR));
    {
        juce::Image shadow (juce::Image::SingleChannel, w, w, true);
        {
            juce::Graphics sg (shadow);
            sg.setColour (juce::Colours::white);
            sg.fillPath (disc, toPx.translated (0.0f, 5.0f * scale));
        }
        shadow.getPixelData()->applySingleChannelBoxBlurEffect (juce::jmax (1, juce::roundToInt (9.0f * scale)));
        ig.setColour (juce::Colours::black.withAlpha (0.9f));
        ig.drawImageAt (shadow, 0, 0, true);
    }

    ig.addTransform (toPx);

    // matte body, lit softly from above
    juce::ColourGradient body (juce::Colour (0xff2a2531), centre.x, centre.y - kDiscR * 0.62f,
                               juce::Colour (0xff131116), centre.x, centre.y + kDiscR * 1.05f, true);
    body.addColour (0.45, juce::Colour (0xff1d1a22));
    ig.setGradientFill (body);
    ig.fillPath (disc);

    // gentle darkening towards the rim
    juce::ColourGradient rim (juce::Colours::transparentBlack, centre.x, centre.y,
                              juce::Colours::black.withAlpha (0.32f), centre.x + kDiscR, centre.y, true);
    rim.addColour (0.78, juce::Colours::transparentBlack);
    ig.setGradientFill (rim);
    ig.fillPath (disc);

    // fine bevel: a highlight along the upper rim fading out by the equator, then a crisp dark edge
    juce::ColourGradient bevel (juce::Colours::white.withAlpha (0.20f), centre.x, centre.y - kDiscR,
                                juce::Colours::white.withAlpha (0.0f), centre.x, centre.y + kDiscR * 0.25f, false);
    ig.setGradientFill (bevel);
    ig.drawEllipse (squareAround (kDiscR - 0.7f), 1.0f);

    ig.setColour (juce::Colours::black.withAlpha (0.65f));
    ig.drawEllipse (squareAround (kDiscR + 0.6f), 1.2f);
}

void MagicKnob::renderGlowLayer (juce::Image& dest, juce::Rectangle<float>& area, const juce::Path& source,
                                 float strokeWidth, float tightRadius, float wideRadius, float scale, bool gradient)
{
    const float extent = kTrackR + strokeWidth + 2.2f * wideRadius;
    const int w = juce::jmax (1, (int) std::ceil (2.0f * extent * scale));
    area = squareAround (extent).withSize ((float) w / scale, (float) w / scale);

    if (dest.getWidth() != w || dest.getFormat() != juce::Image::ARGB)
        dest = juce::Image (juce::Image::ARGB, w, w, true);
    else
        dest.clear (dest.getBounds());

    if (maskImage.getWidth() != w)
        maskImage = juce::Image (juce::Image::SingleChannel, w, w, true);

    const auto toPx = juce::AffineTransform::translation (-area.getX(), -area.getY()).scaled (scale);
    const auto pathBounds = source.getBoundsTransformed (toPx).getSmallestIntegerContainer();

    juce::Graphics dg (dest);
    if (gradient)
    {
        // tinted like the arc: secondary at the start, primary at the head
        const float head = kStartAngle + value * kSweep;
        juce::ColourGradient tint (secondary, pointOnCircle (kTrackR, kStartAngle).transformedBy (toPx),
                                   primary, pointOnCircle (kTrackR, head).transformedBy (toPx), false);
        dg.setGradientFill (tint);
    }
    else
    {
        dg.setColour (primary);
    }

    const std::pair<float, float> layers[] = { { tightRadius, 0.85f }, { wideRadius, 0.55f } };
    for (const auto& [radius, alpha] : layers)
    {
        const int r = juce::jmax (1, juce::roundToInt (radius * scale));
        const auto blurArea = pathBounds.expanded (3 * r).getIntersection (maskImage.getBounds());
        maskImage.clear (blurArea);
        {
            juce::Graphics mg (maskImage);
            mg.setColour (juce::Colours::white);
            mg.strokePath (source, juce::PathStrokeType (strokeWidth, juce::PathStrokeType::curved, juce::PathStrokeType::rounded), toPx);
        }
        maskImage.getPixelData()->applySingleChannelBoxBlurEffectInArea (blurArea, r);
        dg.setOpacity (alpha);
        dg.drawImageAt (maskImage, 0, 0, true);
    }
}

void MagicKnob::renderBloomCache (float scale)
{
    bloomValue = value;
    bloomPrimary = primary;
    bloomSecondary = secondary;

    if (value < 0.002f)
    {
        bloomImage = {};
        return;
    }

    scratch.clear();
    scratch.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, kStartAngle, kStartAngle + value * kSweep, true);
    renderGlowLayer (bloomImage, bloomArea, scratch, kTrackW + 2.0f, 3.5f, 11.0f, scale, true);
}

void MagicKnob::renderFlashCache (float scale)
{
    flashColour = primary;
    scratch.clear();
    scratch.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, kStartAngle, kStartAngle + kSweep, true);
    renderGlowLayer (flashImage, flashArea, scratch, kTrackW + 4.0f, 5.0f, 14.0f, scale, false);
}

void MagicKnob::drawCached (juce::Graphics& g, const juce::Image& img, juce::Rectangle<float> area, float opacity) const
{
    if (img.isNull() || opacity <= 0.002f)
        return;

    // image pixels map 1:1 onto physical pixels (the transform below cancels the canvas scale)
    g.setOpacity (juce::jmin (1.0f, opacity));
    g.drawImageTransformed (img, juce::AffineTransform::scale (area.getWidth() / (float) img.getWidth())
                                                       .translated (area.getX(), area.getY()));
    g.setOpacity (1.0f);
}

//==============================================================================
// painting

juce::Colour MagicKnob::arcColourAt (float t) const noexcept
{
    return secondary.interpolatedWith (primary, juce::jlimit (0.0f, 1.0f, t))
                    .interpolatedWith (juce::Colours::white, 0.35f * throwLevel);
}

void MagicKnob::paint (juce::Graphics& g)
{
   #ifdef KNOB_PROFILE
    KNOB_PROFILE_BEGIN
   #endif
    const float scale = juce::jlimit (0.25f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (std::abs (scale - cacheScale) > 1.0e-3f)
    {
        cacheScale = scale;
        discImage = {};
        bloomImage = {};
        flashImage = {};
        maskImage = {};
        bloomValue = -1.0f;
    }

    if (discImage.isNull())
        renderDiscCache (scale);

    if (std::abs (bloomValue - value) > 5.0e-4f
         || colourDistance (bloomPrimary, primary) > 2 || colourDistance (bloomSecondary, secondary) > 2)
        renderBloomCache (scale);

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(0)
   #endif
    g.setImageResamplingQuality (juce::Graphics::lowResamplingQuality);
    const auto rot = juce::AffineTransform::rotation (rotation, centre.x, centre.y);

    // 1. aura (behind everything)
    if (presence > 0.0f && auraMaxOffset > 0.05f)
    {
        const float vis = presence * smoothstep (0.0f, 5.0f, auraMaxOffset);

        if (rippleAlphaA > 0.002f)
        {
            g.setColour (secondary.withAlpha (rippleAlphaB * vis));
            g.strokePath (rippleB, juce::PathStrokeType (0.8f), rot);
            g.setColour (secondary.interpolatedWith (primary, 0.5f).withAlpha (rippleAlphaA * vis));
            g.strokePath (rippleA, juce::PathStrokeType (0.9f), rot);
        }

        g.setColour (primary.withAlpha ((0.075f + 0.05f * throwLevel) * vis));
        g.fillPath (auraFill, rot);
        g.setColour (primary.withAlpha ((0.55f + 0.3f * throwLevel) * vis));
        g.strokePath (auraPath, juce::PathStrokeType (1.25f), rot);
    }

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(1)
   #endif
    // 2. disc + groove (cached), track
    drawCached (g, discImage, discArea, 1.0f);
   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(2)
   #endif
    g.setColour (Theme::bg3);
    g.strokePath (trackPath, juce::PathStrokeType (kTrackW, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(3)
   #endif
    // 3. THROW lights the whole ring
    if (throwLevel > 0.003f)
    {
        if (flashImage.isNull() || colourDistance (flashColour, primary) > 2)
            renderFlashCache (scale);
        drawCached (g, flashImage, flashArea, 0.9f * throwLevel);
    }

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(4)
   #endif
    // 4. bloom under the value arc, breathing with the wet signal
    drawCached (g, bloomImage, bloomArea, bloomLevel + 0.6f * throwLevel);

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(5)
   #endif
    // 5. value arc, head, tempo dots, text
    drawValueArc (g);
   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(6)
   #endif
    drawHead (g);
   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(7)
   #endif
    drawOrbit (g);
   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(8)
   #endif
    drawText (g);

   #ifdef KNOB_PROFILE
    KNOB_PROFILE_MARK(9)
   #endif
    if (showFocusRing)
    {
        g.setColour (primary.withAlpha (0.55f));
        g.drawEllipse (squareAround (kTrackR + 11.0f), 1.0f);
    }

    paintedBloom = bloomLevel;
    paintedThrow = throwLevel;
    paintedDots = dotsAlpha;
    paintedBeats = beatsShown;
}

void MagicKnob::drawValueArc (juce::Graphics& g)
{
    if (value < 0.002f)
        return;

    const float a0 = kStartAngle;
    const float span = value * kSweep;
    const juce::PathStrokeType stroke (kTrackW, juce::PathStrokeType::curved, juce::PathStrokeType::butt);

    if (span < 0.03f)
    {
        g.setColour (arcColourAt (1.0f));
        arcPiece.clear();
        arcPiece.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, a0, a0 + span, true);
        g.strokePath (arcPiece, stroke);
    }
    else
    {
        // conic gradient, approximated by up to three pieces of <= 90 degrees, each with a linear
        // gradient along its chord (monotone along the piece, seamless at the joins)
        const int pieces = juce::jlimit (1, 3, (int) std::ceil (span / kHalfPi - 1.0e-3f));
        for (int i = 0; i < pieces; ++i)
        {
            const float t0 = (float) i / (float) pieces;
            const float t1 = (float) (i + 1) / (float) pieces;
            const float pa = a0 + span * t0;
            const float pb = a0 + span * t1;

            arcPiece.clear();
            arcPiece.addCentredArc (centre.x, centre.y, kTrackR, kTrackR, 0.0f, pa, pb + (i + 1 < pieces ? 0.02f : 0.0f), true);
            arcGradient.point1 = pointOnCircle (kTrackR, pa);
            arcGradient.point2 = pointOnCircle (kTrackR, pb);
            arcGradient.setColour (0, arcColourAt (t0));
            arcGradient.setColour (1, arcColourAt (t1));
            g.setGradientFill (arcGradient);
            g.strokePath (arcPiece, stroke);
        }
    }

    // rounded start cap
    const auto s = pointOnCircle (kTrackR, a0);
    g.setColour (arcColourAt (0.0f));
    g.fillEllipse (s.x - kTrackW * 0.5f, s.y - kTrackW * 0.5f, kTrackW, kTrackW);
}

void MagicKnob::drawHead (juce::Graphics& g)
{
    const auto p = pointOnCircle (kTrackR, kStartAngle + value * kSweep);

    const float glowAlpha = juce::jmin (1.0f, presence * (0.42f + 0.38f * energy) + 0.45f * throwLevel);
    if (glowAlpha > 0.003f)
    {
        constexpr float r = 20.0f;
        headGlow.point1 = p;
        headGlow.point2 = p.translated (r, 0.0f);
        headGlow.setColour (0, primary.withAlpha (glowAlpha));
        headGlow.setColour (1, primary.withAlpha (0.0f));
        g.setGradientFill (headGlow);
        g.fillEllipse (p.x - r, p.y - r, 2.0f * r, 2.0f * r);
    }

    const auto bright = primary.interpolatedWith (juce::Colours::white, 0.72f);
    const auto core = Theme::textFaint.interpolatedWith (bright, presence);

    g.setColour (Theme::bg0.withAlpha (0.5f));
    g.fillEllipse (p.x - 6.2f, p.y - 6.2f, 12.4f, 12.4f);
    g.setColour (core);
    g.fillEllipse (p.x - 4.6f, p.y - 4.6f, 9.2f, 9.2f);
}

void MagicKnob::drawOrbit (juce::Graphics& g)
{
    if (dotsAlpha < 0.003f)
        return;

    const float base = beatsShown * kHalfPi;                 // a quarter turn per beat, a full turn per bar
    const float frac = beatsShown - std::floor (beatsShown);
    const float pulse = std::exp (-frac * 6.0f);              // brief lift on every beat
    constexpr float trail = 0.55f;
    const auto dotColour = primary.interpolatedWith (juce::Colours::white, 0.3f);
    const juce::PathStrokeType trailStroke (1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);

    for (int k = 0; k < 4; ++k)
    {
        const float a = base + (float) k * kHalfPi;

        trailPath.clear();
        trailPath.addCentredArc (centre.x, centre.y, kOrbitR, kOrbitR, 0.0f, a - trail, a, true);
        trailGradient.point1 = pointOnCircle (kOrbitR, a - trail);
        trailGradient.point2 = pointOnCircle (kOrbitR, a);
        trailGradient.setColour (0, primary.withAlpha (0.0f));
        trailGradient.setColour (1, primary.withAlpha (dotsAlpha * 0.5f));
        g.setGradientFill (trailGradient);
        g.strokePath (trailPath, trailStroke);

        const auto p = pointOnCircle (kOrbitR, a);
        const float r = 1.8f + 0.7f * pulse;
        g.setColour (dotColour.withAlpha (dotsAlpha * (0.75f + 0.25f * pulse)));
        g.fillEllipse (p.x - r, p.y - r, 2.0f * r, 2.0f * r);
    }
}

void MagicKnob::drawText (juce::Graphics& g)
{
    g.setColour (Theme::textFaint);
    captionText.draw (g);

    g.setColour (Theme::textDim.interpolatedWith (Theme::text, 0.35f + 0.65f * presence));
    numberText.draw (g);

    g.setColour (Theme::textDim);
    nameText.draw (g);

    g.setColour (Theme::textFaint);
    taglineText.draw (g);
}
