#include "MagicKnob.h"
#include "Theme.h"
#include "../dsp/Flavours.h"

namespace
{
    constexpr float kPi     = juce::MathConstants<float>::pi;
    constexpr float kTwoPi  = juce::MathConstants<float>::twoPi;

    // geometry (design units): a printed scale around an LED segment ring around a knurled cap
    constexpr float kStartAngle = -0.75f * kPi;    // 7:30, angles are clockwise from 12 o'clock
    constexpr float kSweep      = 1.5f * kPi;      // 270 degrees
    constexpr float kSegInner   = 111.0f, kSegOuter = 125.0f, kSegWidth = 4.2f;
    constexpr float kTickInner  = 130.0f, kTickOuter = 135.0f;   // printed major ticks (every 10)
    constexpr float kNumeralR   = 145.0f;                        // printed numerals 0..10
    constexpr float kDiscR      = 98.0f;           // cap
    constexpr float kFaceR      = 88.0f;           // flat top inside the knurled skirt
    constexpr float kFocusR     = kTickOuter + 3.0f;

    // readout window under the dial (component-local, centred on the knob): MAGIC value | flavour
    constexpr float kWinW = 168.0f, kWinH = 44.0f, kWinTop = 296.0f, kWinSplit = 62.0f;
    constexpr float kChainY = 345.0f;   // signal-chain legend under the window
    constexpr float kGrabRadius = kSegOuter + 14.0f;

    // interaction
    constexpr float kDragPixelsFullRange = 260.0f;
    constexpr float kFine = 0.15f;

    const char* const kMagicID   = "MAGIC";
    const char* const kFlavourID = "FLAVOUR";

    float wrapPi (float a) noexcept
    {
        while (a > kPi)  a -= kTwoPi;
        while (a < -kPi) a += kTwoPi;
        return a;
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

    /** Single-channel image <-> float plane (0..1). */
    void readPlane (const juce::Image& img, std::vector<float>& plane)
    {
        const juce::Image::BitmapData bd (img, juce::Image::BitmapData::readOnly);
        plane.resize ((size_t) bd.width * (size_t) bd.height);
        for (int y = 0; y < bd.height; ++y)
            for (int x = 0; x < bd.width; ++x)
                plane[(size_t) y * (size_t) bd.width + (size_t) x] = (float) *bd.getPixelPointer (x, y) * (1.0f / 255.0f);
    }

    void writePlane (const std::vector<float>& plane, juce::Image& img)
    {
        const juce::Image::BitmapData bd (img, juce::Image::BitmapData::writeOnly);
        for (int y = 0; y < bd.height; ++y)
            for (int x = 0; x < bd.width; ++x)
                *bd.getPixelPointer (x, y) = (juce::uint8) juce::roundToInt (255.0f * juce::jlimit (0.0f, 1.0f,
                                                    plane[(size_t) y * (size_t) bd.width + (size_t) x]));
    }

    /** Three passes of a separable running-sum box blur: close to a Gaussian with sigma ~= radius,
        and O(pixels) whatever the radius (JUCE's built-in single-channel blur is O(pixels x radius)). */
    void blurPlane (std::vector<float>& plane, int w, int h, int radius)
    {
        if (radius < 1 || w < 2 || h < 2)
            return;

        std::vector<float> tmp (plane.size()), column ((size_t) w);
        const float norm = 1.0f / (float) (2 * radius + 1);
        const auto row = [w] (std::vector<float>& v, int y) { return v.data() + (size_t) y * (size_t) w; };

        for (int pass = 0; pass < 3; ++pass)
        {
            for (int y = 0; y < h; ++y)   // horizontal: plane -> tmp
            {
                const float* src = row (plane, y);
                float* dst = row (tmp, y);
                float sum = 0.0f;
                for (int x = 0; x < juce::jmin (radius, w); ++x)
                    sum += src[x];
                for (int x = 0; x < w; ++x)
                {
                    if (x + radius < w)  sum += src[x + radius];
                    dst[x] = sum * norm;
                    if (x - radius >= 0) sum -= src[x - radius];
                }
            }

            std::fill (column.begin(), column.end(), 0.0f);   // vertical: tmp -> plane, row by row
            for (int y = 0; y < juce::jmin (radius, h); ++y)
            {
                const float* src = row (tmp, y);
                for (int x = 0; x < w; ++x)
                    column[(size_t) x] += src[x];
            }
            for (int y = 0; y < h; ++y)
            {
                if (y + radius < h)
                {
                    const float* add = row (tmp, y + radius);
                    for (int x = 0; x < w; ++x)
                        column[(size_t) x] += add[x];
                }
                float* dst = row (plane, y);
                for (int x = 0; x < w; ++x)
                    dst[x] = column[(size_t) x] * norm;
                if (y - radius >= 0)
                {
                    const float* sub = row (tmp, y - radius);
                    for (int x = 0; x < w; ++x)
                        column[(size_t) x] -= sub[x];
                }
            }
        }
    }
}

//==============================================================================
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

    numberFont  = Theme::font (24.0f);
    captionFont = Theme::caps (9.0f, 0.1f);
    nameFont    = Theme::font (15.0f, true);
    chainFont   = Theme::caps (9.5f, 0.08f);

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
    repaint();   // ring, pointer and the readout window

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

    // one rotated, rounded bar per LED segment (filled every paint, so built once here)
    const float mid = 0.5f * (kSegInner + kSegOuter), len = kSegOuter - kSegInner;
    for (int i = 0; i < kSegments; ++i)
    {
        auto& p = segments[(size_t) i];
        p.clear();
        p.addRoundedRectangle (-kSegWidth * 0.5f, -mid - len * 0.5f, kSegWidth, len, 1.2f);
        p.applyTransform (juce::AffineTransform::rotation (kStartAngle + kSweep * (float) i / (float) (kSegments - 1))
                                                .translated (centre.x, centre.y));
    }

    window = { centre.x - kWinW * 0.5f, kWinTop, kWinW, kWinH };
    captionText.clear();
    captionText.addLineOfText (captionFont, "MAGIC", window.getX() + 10.0f, window.getY() + 14.0f);
    captionText.addLineOfText (captionFont, "FLAVOUR", window.getX() + kWinSplit + 10.0f, window.getY() + 14.0f);
    shownNumber = shownFlavour = -1;
    rebuildText();

    cacheScale = 0.0f;   // forces the cached plate to be rebuilt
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
    lastScreenPos = localPointToGlobal (e.position);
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
        const auto d = localPointToGlobal (e.position) - lastScreenPos;
        delta = (d.x - d.y) / kDragPixelsFullRange;
    }

    lastScreenPos = localPointToGlobal (e.position);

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
    repaintKnob (kFocusR + 2.0f);
}

void MagicKnob::focusLost (FocusChangeType)
{
    showFocusRing = false;
    repaintKnob (kFocusR + 2.0f);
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

void MagicKnob::syncFlavour()
{
    // the flavour name follows the parameter (immediate, even when audio is not running)
    if (flavourValue == nullptr)
        return;
    const int f = juce::jlimit (0, (int) charm::numFlavours - 1, juce::roundToInt (flavourValue->load()));
    if (f != shownFlavour)
    {
        rebuildText();
        repaint (window.getUnion ({ 0.0f, kChainY, (float) getWidth(), (float) getHeight() - kChainY }).getSmallestIntegerContainer());
    }
}

void MagicKnob::repaintKnob (float radius)
{
    repaint (squareAround (radius + 2.0f).getSmallestIntegerContainer().getIntersection (getLocalBounds()));
}

//==============================================================================
// text

void MagicKnob::rebuildText()
{
    const int number = juce::roundToInt (value * 100.0f);
    if (number != shownNumber)
    {
        shownNumber = number;
        numberText.clear();
        numberText.addLineOfText (numberFont, juce::String (number), window.getX() + 10.0f, window.getBottom() - 9.0f);
    }

    const int f = flavourValue != nullptr
                    ? juce::jlimit (0, (int) charm::numFlavours - 1, juce::roundToInt (flavourValue->load()))
                    : 0;
    if (f != shownFlavour)
    {
        shownFlavour = f;
        nameText.clear();
        nameText.addLineOfText (nameFont, charm::flavourName (f), window.getX() + kWinSplit + 10.0f, window.getBottom() - 10.0f);
        layoutLine (chainText, chainFont, juce::String::fromUTF8 (charm::flavourChain (f)), centre.x, kChainY + 10.0f, false);
        plateImage = {};   // the static text is composed into the plate cache
    }
}

//==============================================================================
// cached plate (rendered at the physical pixel scale): printed scale, dark LED wells, the cap

void MagicKnob::renderPlateBase (float scale)
{
    // the whole component: dial, readout window and legend
    const int w = juce::jmax (8, (int) std::ceil ((float) getWidth() * scale));
    const int h = juce::jmax (8, (int) std::ceil ((float) getHeight() * scale));
    plateArea = { 0.0f, 0.0f, (float) w / scale, (float) h / scale };
    plateBase = juce::Image (juce::Image::ARGB, w, h, true);
    plateImage = {};

    juce::Graphics ig (plateBase);
    const auto toPx = juce::AffineTransform::translation (-plateArea.getX(), -plateArea.getY()).scaled (scale);

    // cap drop shadow, blurred at full resolution
    juce::Path disc;
    disc.addEllipse (squareAround (kDiscR));
    {
        juce::Image shadow (juce::Image::SingleChannel, w, h, true);
        {
            juce::Graphics sg (shadow);
            sg.setColour (juce::Colours::white);
            sg.fillPath (disc, toPx.translated (0.0f, 4.0f * scale));
        }
        std::vector<float> plane;
        readPlane (shadow, plane);
        blurPlane (plane, w, h, juce::roundToInt (5.0f * scale));
        writePlane (plane, shadow);
        ig.setColour (juce::Colours::black.withAlpha (0.85f));
        ig.drawImageAt (shadow, 0, 0, true);
    }

    ig.addTransform (toPx);

    // printed scale: major ticks and numerals 0..100, the same units as the readout
    ig.setFont (Theme::font (9.5f));
    for (int k = 0; k <= 10; ++k)
    {
        const float a = kStartAngle + kSweep * (float) k / 10.0f;
        ig.setColour (Theme::textFaint);
        ig.drawLine (juce::Line<float> (pointOnCircle (kTickInner, a), pointOnCircle (kTickOuter, a)), 1.2f);
        const auto p = pointOnCircle (kNumeralR + (k == 10 ? 3.0f : 0.0f), a);
        ig.setColour (k == 0 || k == 10 ? Theme::textDim : Theme::textFaint);
        ig.drawText (juce::String (k * 10), juce::Rectangle<float> (26.0f, 12.0f).withCentre (p), juce::Justification::centred, false);
    }

    // readout window: a recessed well with a divider between the two fields
    ig.setColour (Theme::bg0.withAlpha (0.8f));
    ig.fillRoundedRectangle (window, 4.0f);
    ig.setColour (Theme::line);
    ig.drawRoundedRectangle (window.reduced (0.5f), 4.0f, 1.0f);
    ig.fillRect (juce::Rectangle<float> (window.getX() + kWinSplit, window.getY() + 8.0f, 1.0f, window.getHeight() - 16.0f));

    // LED wells: dark, with a faint tint of the lamp behind the lens
    ig.setColour (Theme::bg0.interpolatedWith (Theme::lamp, 0.08f));
    for (const auto& seg : segments)
        ig.fillPath (seg);

    // cap: knurled skirt around a flat matte top
    ig.setGradientFill (juce::ColourGradient::vertical (juce::Colour (0xff2c2b29), centre.y - kDiscR,
                                                        juce::Colour (0xff141413), centre.y + kDiscR));
    ig.fillPath (disc);

    constexpr int ridges = 96;
    for (int k = 0; k < ridges; ++k)
    {
        const float a = kTwoPi * (float) k / (float) ridges;
        const float light = 0.5f + 0.5f * std::cos (a);   // ridges facing up catch more light
        ig.setColour ((k % 2 == 0 ? juce::Colours::white.withAlpha (0.025f + 0.05f * light)
                                  : juce::Colours::black.withAlpha (0.22f)));
        ig.drawLine (juce::Line<float> (pointOnCircle (kFaceR + 1.5f, a), pointOnCircle (kDiscR - 0.8f, a)), 1.1f);
    }

    juce::Path face;
    face.addEllipse (squareAround (kFaceR));
    ig.setGradientFill (juce::ColourGradient::vertical (juce::Colour (0xff252422), centre.y - kFaceR,
                                                        juce::Colour (0xff1a1918), centre.y + kFaceR));
    ig.fillPath (face);
    ig.setColour (juce::Colours::black.withAlpha (0.55f));   // the step down from the face to the skirt
    ig.drawEllipse (squareAround (kFaceR + 0.6f), 1.2f);
    juce::ColourGradient bevel (juce::Colours::white.withAlpha (0.12f), centre.x, centre.y - kFaceR,
                                juce::Colours::white.withAlpha (0.0f), centre.x, centre.y, false);
    ig.setGradientFill (bevel);
    ig.drawEllipse (squareAround (kFaceR - 0.6f), 1.0f);

    ig.setColour (juce::Colours::black.withAlpha (0.65f));
    ig.drawEllipse (squareAround (kDiscR + 0.6f), 1.2f);
}

void MagicKnob::composePlate (float scale)
{
    // the base plus the static text (field captions, flavour name, signal chain); cheap, redone on flavour change
    plateImage = plateBase.createCopy();
    juce::Graphics ig (plateImage);
    ig.addTransform (juce::AffineTransform::translation (-plateArea.getX(), -plateArea.getY()).scaled (scale));
    ig.setColour (Theme::textDim);
    captionText.draw (ig);
    ig.setColour (Theme::text);
    nameText.draw (ig);
    ig.setColour (Theme::textDim);
    chainText.draw (ig);
}

void MagicKnob::drawCached (juce::Graphics& g, const juce::Image& img, juce::Rectangle<float> area) const
{
    if (img.isNull())
        return;

    // image pixels map 1:1 onto physical pixels (the transform below cancels the canvas scale)
    g.drawImageTransformed (img, juce::AffineTransform::scale (area.getWidth() / (float) img.getWidth())
                                                       .translated (area.getX(), area.getY()));
}

//==============================================================================
// painting

void MagicKnob::paint (juce::Graphics& g)
{
    const float scale = juce::jlimit (0.25f, 8.0f, g.getInternalContext().getPhysicalPixelScaleFactor());
    if (std::abs (scale - cacheScale) > 1.0e-3f || plateBase.isNull())
    {
        cacheScale = scale;
        renderPlateBase (scale);
    }
    if (plateImage.isNull())
        composePlate (scale);

    g.setImageResamplingQuality (juce::Graphics::lowResamplingQuality);
    drawCached (g, plateImage, plateArea);

    // LED ring: segment i sits at value i / (kSegments - 1), the same place as the pointer and the printed scale.
    // It is fully lit once the value reaches it; the next one lights partly, so the ring moves smoothly.
    const float pos = value * (float) (kSegments - 1);
    const auto well = Theme::bg0.interpolatedWith (Theme::lamp, 0.08f);
    for (int i = 0; i < kSegments; ++i)
    {
        const float amount = i == 0 ? (value > 0.0005f ? 1.0f : 0.0f) : juce::jlimit (0.0f, 1.0f, pos - (float) (i - 1));
        if (amount <= 0.0f)
            break;
        g.setColour (well.interpolatedWith (Theme::lamp, amount));
        g.fillPath (segments[(size_t) i]);
    }

    // pointer: a line from the middle of the cap out across the knurled skirt
    const float a = kStartAngle + value * kSweep;
    g.setColour (Theme::text);
    g.drawLine (juce::Line<float> (pointOnCircle (kFaceR * 0.45f, a), pointOnCircle (kDiscR - 0.5f, a)), 3.0f);

    g.setColour (Theme::text);
    numberText.draw (g);

    if (showFocusRing)
    {
        g.setColour (Theme::lamp.withAlpha (0.6f));
        g.drawEllipse (squareAround (kFocusR), 1.0f);
    }
}
