#include "FlavourBar.h"
#include "Theme.h"
#include "../dsp/Flavours.h"

namespace
{
    constexpr float kPi = juce::MathConstants<float>::pi;
    const char* const kFlavourID = "FLAVOUR";

    constexpr float kChipH = 30.0f;
    constexpr float kChipGap = 6.0f;
    constexpr float kGlyphW = 12.0f;
    constexpr float kGlyphGap = 6.0f;
    constexpr float kGlyphStroke = 1.2f;
    constexpr int kRadioGroup = 0x43484d52;

    /** Line glyphs, drawn in a 12 x 12 box centred on the origin, all with the same stroke weight. */
    juce::Path makeGlyph (int flavour)
    {
        juce::Path p;

        switch (flavour)
        {
            case charm::tapeEcho:   // two reels joined by the tape
                p.addEllipse (-5.6f, -3.4f, 5.0f, 5.0f);
                p.addEllipse ( 0.6f, -3.4f, 5.0f, 5.0f);
                p.addEllipse (-3.55f, -1.35f, 0.9f, 0.9f);
                p.addEllipse ( 2.65f, -1.35f, 0.9f, 0.9f);
                p.startNewSubPath (-3.1f, 1.6f);
                p.lineTo (3.1f, 1.6f);
                break;

            case charm::dream:      // a soft cloud
                p.startNewSubPath (-3.6f, 3.0f);
                p.cubicTo (-6.1f, 3.0f, -6.3f, -0.6f, -3.7f, -0.6f);
                p.cubicTo (-3.4f, -3.6f, 0.6f, -4.6f, 1.9f, -1.7f);
                p.cubicTo (4.0f, -2.6f, 6.3f, -0.6f, 5.4f, 1.5f);
                p.cubicTo (5.0f, 2.5f, 4.4f, 3.0f, 3.6f, 3.0f);
                p.closeSubPath();
                break;

            case charm::crystal:    // a four-point sparkle with a small companion
                p.startNewSubPath (-0.8f, -5.6f);
                p.quadraticTo (-0.2f, -1.0f, 4.0f, -0.2f);
                p.quadraticTo (-0.2f, 0.6f, -0.8f, 5.2f);
                p.quadraticTo (-1.4f, 0.6f, -5.6f, -0.2f);
                p.quadraticTo (-1.4f, -1.0f, -0.8f, -5.6f);
                p.closeSubPath();
                p.startNewSubPath (4.3f, -5.4f);
                p.lineTo (4.3f, -2.6f);
                p.startNewSubPath (2.9f, -4.0f);
                p.lineTo (5.7f, -4.0f);
                break;

            case charm::grit:       // a flame with an inner lick
                p.startNewSubPath (0.0f, 5.6f);
                p.cubicTo (-3.3f, 5.6f, -4.7f, 2.7f, -3.4f, 0.1f);
                p.cubicTo (-2.6f, -1.5f, -0.9f, -2.5f, -0.5f, -5.6f);
                p.cubicTo (1.9f, -4.0f, 4.5f, -1.2f, 3.9f, 2.0f);
                p.cubicTo (3.6f, 4.3f, 2.0f, 5.6f, 0.0f, 5.6f);
                p.closeSubPath();
                p.startNewSubPath (0.0f, 3.6f);
                p.cubicTo (-1.2f, 3.6f, -1.6f, 2.3f, -0.9f, 1.3f);
                p.cubicTo (-0.4f, 0.6f, 0.3f, 0.1f, 0.4f, -0.9f);
                p.cubicTo (1.4f, 0.2f, 1.8f, 1.6f, 1.3f, 2.6f);
                break;

            case charm::wide:       // outward double arrow
                p.startNewSubPath (-5.4f, 0.0f);
                p.lineTo (5.4f, 0.0f);
                p.startNewSubPath (-2.8f, -2.7f);
                p.lineTo (-5.5f, 0.0f);
                p.lineTo (-2.8f, 2.7f);
                p.startNewSubPath (2.8f, -2.7f);
                p.lineTo (5.5f, 0.0f);
                p.lineTo (2.8f, 2.7f);
                break;

            case charm::dub:        // speaker with echo arcs
                p.startNewSubPath (-5.6f, -1.5f);
                p.lineTo (-3.7f, -1.5f);
                p.lineTo (-1.2f, -3.9f);
                p.lineTo (-1.2f, 3.9f);
                p.lineTo (-3.7f, 1.5f);
                p.lineTo (-5.6f, 1.5f);
                p.closeSubPath();
                p.addCentredArc (-0.6f, 0.0f, 2.6f, 2.6f, 0.0f, kPi * 0.3f, kPi * 0.7f, true);
                p.addCentredArc (-0.6f, 0.0f, 5.2f, 5.2f, 0.0f, kPi * 0.3f, kPi * 0.7f, true);
                break;

            case charm::numFlavours:
            default:
                p.addEllipse (-3.0f, -3.0f, 6.0f, 6.0f);
                break;
        }

        // optically centre the glyph in its box
        const auto b = p.getBounds();
        p.applyTransform (juce::AffineTransform::translation (-b.getCentreX(), -b.getCentreY()));
        return p;
    }

    /** Ink width of a line of text (kerning-exact), laid out at the origin. */
    float layoutLabel (juce::GlyphArrangement& ga, const juce::Font& font, const juce::String& text)
    {
        ga.clear();
        ga.addLineOfText (font, text, 0.0f, 0.0f);
        juce::Path ink;
        ga.createPath (ink);
        const auto b = ink.getBounds();
        ga.moveRangeOfGlyphs (0, -1, -b.getX(), -b.getCentreY());   // ink starts at x = 0, centred on y = 0
        return b.getWidth();
    }
}

//==============================================================================
class FlavourBar::Chip : public juce::Button
{
public:
    Chip (FlavourBar& ownerBar, int chipIndex)
        : juce::Button (charm::flavourName (chipIndex)), owner (ownerBar), index (chipIndex)
    {
        setWantsKeyboardFocus (false);   // the bar takes focus; arrows move the selection
        setClickingTogglesState (false);
        setToggleable (true);
        setRadioGroupId (kRadioGroup, juce::dontSendNotification);
        setTitle (charm::flavourName (chipIndex));
        setTooltip (charm::flavourTagline (chipIndex));
        setDescription (juce::String ("Flavour: ") + charm::flavourTagline (chipIndex));
        onClick = [this] { owner.select (index); };
    }

    void paintButton (juce::Graphics&, bool, bool) override {}   // the bar draws the chips (glows spill outside)

protected:
    void buttonStateChanged() override   { owner.chipStateChanged(); }

private:
    FlavourBar& owner;
    const int index;
};

//==============================================================================
FlavourBar::FlavourBar (juce::AudioProcessorValueTreeState& state)
{
    setOpaque (false);
    setWantsKeyboardFocus (true);
    setTitle ("Flavour");
    setDescription ("Chooses the character MAGIC moves through.");
    setHelpText ("Left and right arrows change the flavour.");

    for (int i = 0; i < kNumChips; ++i)
    {
        chips[(size_t) i] = std::make_unique<Chip> (*this, i);
        addAndMakeVisible (*chips[(size_t) i]);
        glyphs[(size_t) i] = makeGlyph (i);
    }

    param = state.getParameter (kFlavourID);
    jassert (param != nullptr);

    if (param != nullptr)
    {
        attachment = std::make_unique<juce::ParameterAttachment> (*param,
                                                                  [this] (float v) { parameterChanged (v); },
                                                                  state.undoManager);
        attachment->sendInitialUpdate();
    }

    setSize (kWidth, kHeight);
}

FlavourBar::~FlavourBar()
{
    stopTimer();
}

//==============================================================================
void FlavourBar::setAccent (juce::Colour c)
{
    if (c == accent)
        return;

    accent = c;
    if (showFocusRing)
        repaint();
}

void FlavourBar::select (int index)
{
    index = juce::jlimit (0, kNumChips - 1, index);
    if (attachment != nullptr)
        attachment->setValueAsCompleteGesture ((float) index);   // one undo step, one host gesture
}

void FlavourBar::parameterChanged (float newValue)
{
    selected = juce::jlimit (0, kNumChips - 1, juce::roundToInt (newValue));

    for (int i = 0; i < kNumChips; ++i)
        chips[(size_t) i]->setToggleState (i == selected, juce::dontSendNotification);

    if (isShowing())
    {
        chipStateChanged();   // ease the highlight across
    }
    else
    {
        for (int i = 0; i < kNumChips; ++i)
            selectAmount[(size_t) i] = i == selected ? 1.0f : 0.0f;
    }
    repaint();
}

void FlavourBar::chipStateChanged()
{
    if (! isTimerRunning())
    {
        lastTickMs = juce::Time::getMillisecondCounterHiRes();
        startTimerHz (60);
    }
}

void FlavourBar::timerCallback()
{
    const double now = juce::Time::getMillisecondCounterHiRes();
    const float dt = juce::jlimit (0.001f, 0.1f, (float) ((now - lastTickMs) * 0.001));
    lastTickMs = now;

    const float hoverRate  = 1.0f - std::exp (-dt / 0.06f);
    const float selectRate = 1.0f - std::exp (-dt / 0.07f);
    bool moving = false;

    for (int i = 0; i < kNumChips; ++i)
    {
        const auto& chip = *chips[(size_t) i];
        const float hoverTarget = chip.isOver() || chip.isDown() ? 1.0f : 0.0f;
        const float selectTarget = i == selected ? 1.0f : 0.0f;

        auto step = [&moving] (float& v, float target, float rate)
        {
            if (std::abs (target - v) < 0.004f) { v = target; return; }
            v += (target - v) * rate;
            moving = true;
        };

        const float h0 = hoverAmount[(size_t) i], s0 = selectAmount[(size_t) i];
        step (hoverAmount[(size_t) i], hoverTarget, hoverRate);
        step (selectAmount[(size_t) i], selectTarget, selectRate);

        if (std::abs (h0 - hoverAmount[(size_t) i]) > 0.0f || std::abs (s0 - selectAmount[(size_t) i]) > 0.0f)
            repaint (chipBounds[(size_t) i].expanded (8.0f).getSmallestIntegerContainer());
    }

    if (! moving)
        stopTimer();
}

//==============================================================================
void FlavourBar::resized()
{
    // Size the chips to their labels (TAPE ECHO is much longer than DUB) so every chip gets the same
    // breathing room, and fill the full width. Shrink the type a touch if the row would not fit.
    std::array<float, kNumChips> inkW {};
    juce::Font font = Theme::label();
    float pad = 0.0f;

    for (float size = 10.5f; size >= 8.5f; size -= 0.25f)
    {
        font = Theme::font (size, true).withExtraKerningFactor (0.1f);
        float total = 0.0f;
        for (int i = 0; i < kNumChips; ++i)
        {
            inkW[(size_t) i] = layoutLabel (labels[(size_t) i], font, Theme::flavourShort (i));
            total += inkW[(size_t) i] + kGlyphW + kGlyphGap;
        }
        pad = ((float) getWidth() - total - kChipGap * (float) (kNumChips - 1)) / (float) (2 * kNumChips);
        if (pad >= 8.0f)
            break;
    }

    const float y = ((float) getHeight() - kChipH) * 0.5f;
    float x = 0.0f;

    for (int i = 0; i < kNumChips; ++i)
    {
        const auto idx = (size_t) i;
        const float w = inkW[idx] + kGlyphW + kGlyphGap + 2.0f * pad;
        chipBounds[idx] = { x, y, w, kChipH };

        chipShapes[idx].clear();
        chipShapes[idx].addRoundedRectangle (chipBounds[idx].reduced (0.5f), kChipH * 0.5f - 0.5f);

        const float contentX = x + pad;
        const float cy = y + kChipH * 0.5f;
        glyphPlacement[idx] = juce::AffineTransform::translation (contentX + kGlyphW * 0.5f, cy);

        layoutLabel (labels[idx], font, Theme::flavourShort (i));
        labels[idx].moveRangeOfGlyphs (0, -1, contentX + kGlyphW + kGlyphGap, cy);

        chips[idx]->setBounds (chipBounds[idx].getSmallestIntegerContainer());
        x += w + kChipGap;
    }
}

void FlavourBar::paint (juce::Graphics& g)
{
    const juce::PathStrokeType glyphStroke (kGlyphStroke, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
    const juce::PathStrokeType outline (1.0f);

    for (int i = 0; i < kNumChips; ++i)
    {
        const auto idx = (size_t) i;
        const float sel = selectAmount[idx];
        const float hov = hoverAmount[idx] * (1.0f - sel);
        const bool down = chips[idx]->isDown();
        const auto c = Theme::accent (i);
        const auto& shape = chipShapes[idx];
        const auto lift = juce::AffineTransform::translation (0.0f, down ? 0.0f : -1.0f * hov);

        if (hov > 0.01f)   // soft contact shadow under a lifted chip
        {
            g.setColour (juce::Colours::black.withAlpha (0.35f * hov));
            g.fillPath (shape, juce::AffineTransform::translation (0.0f, 1.5f));
        }

        if (sel > 0.01f)
            Theme::glow (g, shape, c, 1.0f, 0.55f * sel);

        g.setColour (Theme::bg2.interpolatedWith (Theme::bg3, hov));
        g.fillPath (shape, lift);

        if (sel > 0.01f)
        {
            g.setColour (c.withAlpha (0.15f * sel));
            g.fillPath (shape, lift);
        }

        g.setColour (Theme::line.interpolatedWith (c.withAlpha (0.9f), sel));
        g.strokePath (shape, outline, lift);

        // glyph carries a hint of its flavour colour even when not selected
        g.setColour (Theme::textFaint.interpolatedWith (c, 0.35f + 0.65f * juce::jmax (sel, 0.5f * hov)));
        g.strokePath (glyphs[idx], glyphStroke, glyphPlacement[idx].followedBy (lift));

        g.setColour (Theme::textDim.interpolatedWith (Theme::text, juce::jmax (sel, 0.6f * hov)));
        labels[idx].draw (g, lift);
    }

    if (showFocusRing)
    {
        const auto r = chipBounds[(size_t) selected].expanded (3.0f);
        g.setColour (accent.withAlpha (0.7f));
        g.drawRoundedRectangle (r, r.getHeight() * 0.5f, 1.0f);
    }
}

//==============================================================================
bool FlavourBar::keyPressed (const juce::KeyPress& key)
{
    const int code = key.getKeyCode();

    if (code == juce::KeyPress::leftKey)        select (selected - 1);
    else if (code == juce::KeyPress::rightKey)  select (selected + 1);
    else if (code == juce::KeyPress::homeKey)   select (0);
    else if (code == juce::KeyPress::endKey)    select (kNumChips - 1);
    else return false;

    return true;
}

void FlavourBar::focusGained (FocusChangeType cause)
{
    showFocusRing = (cause == focusChangedByTabKey);
    repaint();
}

void FlavourBar::focusLost (FocusChangeType)
{
    showFocusRing = false;
    repaint();
}

std::unique_ptr<juce::AccessibilityHandler> FlavourBar::createAccessibilityHandler()
{
    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::group);
}
