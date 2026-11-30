#include "FlavourBar.h"
#include "Theme.h"
#include "../dsp/Flavours.h"

namespace
{
    const char* const kFlavourID = "FLAVOUR";

    constexpr float kChipH = 30.0f;
    constexpr float kChipGap = 6.0f;
    constexpr float kLedD = 6.0f;      // LED diameter
    constexpr float kLedGap = 7.0f;    // LED to legend
    constexpr int kRadioGroup = 0x43484d52;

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

    void paintButton (juce::Graphics&, bool, bool) override {}   // the bar draws the keys (one pass, shared layout)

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
            total += inkW[(size_t) i] + kLedD + kLedGap;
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
        const float w = inkW[idx] + kLedD + kLedGap + 2.0f * pad;
        chipBounds[idx] = { x, y, w, kChipH };

        const float contentX = x + pad;
        const float cy = y + kChipH * 0.5f;
        ledCentres[idx] = { contentX + kLedD * 0.5f, cy };

        layoutLabel (labels[idx], font, Theme::flavourShort (i));
        labels[idx].moveRangeOfGlyphs (0, -1, contentX + kLedD + kLedGap, cy);

        chips[idx]->setBounds (chipBounds[idx].getSmallestIntegerContainer());
        x += w + kChipGap;
    }
}

void FlavourBar::paint (juce::Graphics& g)
{
    // Mode keys: the selected one is latched in and its LED is lit in that flavour's colour.
    for (int i = 0; i < kNumChips; ++i)
    {
        const auto idx = (size_t) i;
        const float sel = selectAmount[idx];
        const auto& chip = *chips[idx];
        const bool latched = i == selected;
        const auto face = Theme::key (g, chipBounds[idx], chip.isOver(), chip.isDown(), latched);
        const float dy = face.getY() - (chipBounds[idx].getY() + 0.5f);   // a pressed key moves its legend too

        Theme::led (g, ledCentres[idx].translated (0.0f, dy), kLedD, Theme::flavourLed (i), sel);

        g.setColour (Theme::textDim.interpolatedWith (Theme::text, juce::jmax (sel, chip.isOver() ? 0.6f : 0.0f)));
        labels[idx].draw (g, juce::AffineTransform::translation (0.0f, dy));
    }

    if (showFocusRing)
    {
        const auto r = chipBounds[(size_t) selected].expanded (3.0f);
        g.setColour (accent.withAlpha (0.7f));
        g.drawRoundedRectangle (r, Theme::keyRadius + 2.0f, 1.0f);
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
