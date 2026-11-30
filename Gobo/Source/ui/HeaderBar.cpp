#include "HeaderBar.h"
#include "../PluginProcessor.h"

namespace
{
    juce::String utf8 (const char* s) { return juce::String (juce::CharPointer_UTF8 (s)); }
    juce::String midDot()             { return utf8 ("\xc2\xb7"); }       // ·
    juce::String minusSign()          { return utf8 ("\xe2\x88\x92"); }   // −
    juce::String ellipsis()           { return utf8 ("\xe2\x80\xa6"); }   // …

    float textWidth (const juce::Font& f, const juce::String& s)
    {
        return juce::GlyphArrangement::getStringWidth (f, s);
    }

    /** "−14.2" with a true minus sign, and never "−0.0". */
    juce::String signedText (float v, int decimals)
    {
        const auto digits = juce::String (std::abs (v), decimals);
        return (v < 0.0f && digits.getDoubleValue() > 0.0 ? minusSign() : juce::String()) + digits;
    }

    juce::Font labelFont() { return theme::ui (10.5f, true).withExtraKerningFactor (0.08f); }

    void drawFocusRing (juce::Graphics& g, juce::Rectangle<float> r, float corner)
    {
        g.setColour (theme::amber.withAlpha (0.7f));
        g.drawRoundedRectangle (r.reduced (1.0f), corner, 1.0f);
    }

    /**
        GOBO wordmark: geometric monoline capitals with cap height H and stroke w, built
        as centre-lines and stroked once. Round letters overshoot the cap height slightly
        (as in any well-drawn typeface) so they look as tall as the flat-topped B.
        Returns the filled outline with its cap box starting at the origin.
    */
    juce::Path makeWordmark (float H, float w, float& advanceOut)
    {
        using juce::MathConstants;
        const float half  = w * 0.5f;
        const float over  = H * 0.015f;
        const float D     = H + 2.0f * over;          // outer diameter of O and G
        const float r     = (D - w) * 0.5f;           // centre-line radius
        const float cy    = H * 0.5f;
        const float gapRound    = H * 0.12f;          // optical spacing next to round sides
        const float gapStraight = H * 0.15f;          // ... next to the B's stem

        juce::Path lines;
        float x = 0.0f;

        // G: a bar from the centre out to 3 o'clock, then the bowl clockwise, open at the top right
        {
            const float cx = x + D * 0.5f;
            lines.startNewSubPath (cx + H * 0.06f, cy);
            lines.lineTo (cx + r, cy);
            lines.addCentredArc (cx, cy, r, r, 0.0f, MathConstants<float>::halfPi,
                                 MathConstants<float>::twoPi + MathConstants<float>::pi * 0.21f, false);
            x += D + gapRound;
        }

        // O
        lines.addEllipse (x + half, cy - r, 2.0f * r, 2.0f * r);
        x += D + gapStraight;

        // B: two clockwise loops sharing the stem; the top bowl is slightly smaller
        {
            const float sx = x + half;
            const float yT = half, yB = H - half, yM = H * 0.47f;
            const float rt = (yM - yT) * 0.5f, rb = (yB - yM) * 0.5f;
            const float topX = x + H * 0.58f - half - rt;
            const float botX = x + H * 0.64f - half - rb;

            lines.startNewSubPath (sx, yM);
            lines.lineTo (sx, yT);
            lines.lineTo (topX, yT);
            lines.addCentredArc (topX, yT + rt, rt, rt, 0.0f, 0.0f, MathConstants<float>::pi, false);
            lines.closeSubPath();

            lines.startNewSubPath (sx, yM);
            lines.lineTo (botX, yM);
            lines.addCentredArc (botX, yM + rb, rb, rb, 0.0f, 0.0f, MathConstants<float>::pi, false);
            lines.lineTo (sx, yB);
            lines.closeSubPath();
            x += H * 0.64f + gapRound;
        }

        // O
        lines.addEllipse (x + half, cy - r, 2.0f * r, 2.0f * r);
        x += D;

        juce::Path filled;
        juce::PathStrokeType (w, juce::PathStrokeType::mitered, juce::PathStrokeType::butt)
            .createStrokedPath (filled, lines);
        advanceOut = x;
        return filled;
    }

    // Preset menu result ids: presets are index + 1, actions live above them.
    constexpr int kSaveId = 100000, kDeleteId = 100001, kRevealId = 100002;
}

//==============================================================================
/** Flat header button: an optional vector glyph and/or a tracked uppercase label. */
class HeaderBar::HeaderButton final : public juce::Button
{
public:
    enum class Glyph { none, previous, next, copy, undo, redo };

    HeaderButton (Glyph g, const juce::String& name, const juce::String& label, bool framedButton)
        : juce::Button (name), glyph (g), text (label), framed (framedButton)
    {
        setTitle (name);
        setWantsKeyboardFocus (true);
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        const bool enabled = isEnabled();
        const bool on = getToggleState();
        over = over && enabled;

        if (on)
        {
            // engaged toggle (Bypass): a neutral, lit button; colour stays reserved for meaning
            g.setColour (theme::text.withAlpha (down ? 0.75f : (over ? 0.95f : 0.88f)));
            g.fillRoundedRectangle (r, 4.0f);
        }
        else if (framed)
        {
            auto fill = theme::raised;
            if (over) fill = fill.brighter (0.06f);
            if (down) fill = fill.darker (0.12f);
            g.setColour (fill);
            g.fillRoundedRectangle (r, 4.0f);
            g.setColour (theme::hairline);
            g.drawRoundedRectangle (r, 4.0f, 1.0f);
        }
        else if (over)
        {
            g.setColour (theme::text.withAlpha (down ? 0.10f : 0.06f));
            g.fillRoundedRectangle (r.reduced (2.0f), 3.0f);
        }

        if (hasKeyboardFocus (false))
            drawFocusRing (g, r, 4.0f);

        const auto ink = on ? theme::plotBg
                            : (! enabled ? theme::textFaint : (over ? theme::text : theme::textDim));

        if (glyph != Glyph::none)
        {
            // 12 x 12 design box, centred
            const auto box = juce::Rectangle<float> (12.0f, 12.0f).withCentre (r.getCentre());
            g.setColour (ink);
            g.strokePath (glyphPath(), juce::PathStrokeType (1.35f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded),
                          juce::AffineTransform::translation (box.getX(), box.getY()));
        }

        if (text.isNotEmpty())
        {
            g.setColour (ink);
            g.setFont (labelFont());
            g.drawText (text, getLocalBounds(), juce::Justification::centred, false);
        }
    }

private:
    juce::Path glyphPath() const
    {
        using juce::MathConstants;
        juce::Path p;
        switch (glyph)
        {
            case Glyph::previous:
                p.startNewSubPath (7.5f, 2.5f); p.lineTo (4.0f, 6.0f); p.lineTo (7.5f, 9.5f);
                break;
            case Glyph::next:
                p.startNewSubPath (4.5f, 2.5f); p.lineTo (8.0f, 6.0f); p.lineTo (4.5f, 9.5f);
                break;
            case Glyph::copy:
                // the back sheet shows only its top-left corner; the front sheet is complete
                p.startNewSubPath (2.0f, 7.5f); p.lineTo (2.0f, 2.0f); p.lineTo (7.5f, 2.0f);
                p.addRoundedRectangle (4.5f, 4.5f, 5.8f, 5.8f, 1.0f);
                break;
            case Glyph::undo:
            case Glyph::redo:
                p.startNewSubPath (4.9f, 2.6f); p.lineTo (2.4f, 5.1f); p.lineTo (4.9f, 7.6f);
                p.startNewSubPath (2.4f, 5.1f); p.lineTo (7.0f, 5.1f);
                p.addCentredArc (7.0f, 7.6f, 2.5f, 2.5f, 0.0f, 0.0f, MathConstants<float>::pi, false);
                p.lineTo (4.2f, 10.1f);
                if (glyph == Glyph::redo)
                    p.applyTransform (juce::AffineTransform::scale (-1.0f, 1.0f).translated (12.0f, 0.0f));
                break;
            case Glyph::none:
                break;
        }
        return p;
    }

    Glyph glyph;
    juce::String text;
    bool framed;
};

//==============================================================================
/** The preset name between the arrows; clicking it opens the preset menu. */
class HeaderBar::PresetNameButton final : public juce::Button
{
public:
    PresetNameButton() : juce::Button ("Preset")
    {
        setTitle ("Preset");
        setWantsKeyboardFocus (true);
    }

    void setPreset (const juce::String& name, bool modified)
    {
        presetText = name;
        edited = modified;
        setDescription (name + (modified ? " (edited)" : ""));
        repaint();
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        auto r = getLocalBounds();
        if (over || down)
        {
            g.setColour (theme::text.withAlpha (down ? 0.09f : 0.05f));
            g.fillRect (r.reduced (0, 1));
        }
        if (hasKeyboardFocus (false))
            drawFocusRing (g, r.toFloat(), 3.0f);

        // caret: this name is a menu
        const auto caret = r.removeFromRight (18).toFloat().withSizeKeepingCentre (7.0f, 4.0f);
        juce::Path chevron;
        chevron.startNewSubPath (caret.getX(), caret.getY());
        chevron.lineTo (caret.getCentreX(), caret.getBottom());
        chevron.lineTo (caret.getRight(), caret.getY());
        g.setColour (over ? theme::text : theme::textDim);
        g.strokePath (chevron, juce::PathStrokeType (1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // name, centred; an edited preset gets a dim asterisk
        const auto area = r.withTrimmedLeft (6).toFloat();
        const auto font = theme::ui (12.0f);
        const juce::String marker = edited ? " *" : "";
        const float markerW = edited ? textWidth (font, marker) : 0.0f;
        const float nameW = juce::jmin (textWidth (font, presetText), area.getWidth() - markerW);
        const float x0 = area.getCentreX() - (nameW + markerW) * 0.5f;

        g.setFont (font);
        g.setColour (theme::text);
        g.drawText (presetText, juce::Rectangle<float> (x0, area.getY(), nameW + 1.0f, area.getHeight()),
                    juce::Justification::centredLeft, true);
        if (edited)
        {
            g.setColour (theme::textDim);
            g.drawText (marker, juce::Rectangle<float> (x0 + nameW, area.getY(), markerW + 2.0f, area.getHeight()),
                        juce::Justification::centredLeft, false);
        }
    }

private:
    juce::String presetText;
    bool edited = false;
};

//==============================================================================
/** Two connected segments, A and B. Mouse, arrow keys, A / B keys or Space. */
class HeaderBar::AbSwitch final : public juce::Component,
                                  public juce::SettableTooltipClient
{
public:
    std::function<void (int)> onSelect;

    AbSwitch()
    {
        setWantsKeyboardFocus (true);
        setTitle ("A/B compare");
        setDescription ("Two independent settings slots for comparing. Switching stores the current settings in the slot you leave.");
        setTooltip ("A/B compare\nTwo settings slots. Switching keeps what you had in the slot you leave.");
    }

    void setSlot (int s)
    {
        if (s == slot) return;
        slot = s;
        repaint();
        if (auto* h = getAccessibilityHandler())
            h->notifyAccessibilityEvent (juce::AccessibilityEvent::valueChanged);
    }

    void paint (juce::Graphics& g) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (theme::raised);
        g.fillRoundedRectangle (r, 4.0f);

        g.setFont (theme::ui (11.5f, true));
        for (int i = 0; i < 2; ++i)
        {
            const auto seg = r.withWidth (r.getWidth() * 0.5f).translated ((float) i * r.getWidth() * 0.5f, 0.0f);
            if (i == slot)
            {
                g.setColour (theme::lineStrong);
                g.fillRoundedRectangle (seg.reduced (2.0f), 3.0f);
            }
            else if (i == hover)
            {
                g.setColour (theme::text.withAlpha (0.06f));
                g.fillRoundedRectangle (seg.reduced (2.0f), 3.0f);
            }
            g.setColour (i == slot ? theme::text : theme::textDim);
            g.drawText (i == 0 ? "A" : "B", seg, juce::Justification::centred, false);
        }

        g.setColour (hasKeyboardFocus (false) ? theme::amber.withAlpha (0.7f) : theme::hairline);
        g.drawRoundedRectangle (r, 4.0f, 1.0f);
    }

    void mouseDown (const juce::MouseEvent& e) override  { choose (segmentAt (e.x)); }
    void mouseMove (const juce::MouseEvent& e) override  { setHover (segmentAt (e.x)); }
    void mouseExit (const juce::MouseEvent&) override    { setHover (-1); }

    bool keyPressed (const juce::KeyPress& k) override
    {
        const auto c = juce::CharacterFunctions::toUpperCase (k.getTextCharacter());
        if (k.isKeyCode (juce::KeyPress::leftKey)  || c == 'A') { choose (0); return true; }
        if (k.isKeyCode (juce::KeyPress::rightKey) || c == 'B') { choose (1); return true; }
        if (k.isKeyCode (juce::KeyPress::spaceKey) || k.isKeyCode (juce::KeyPress::returnKey)) { choose (1 - slot); return true; }
        return false;
    }

    void focusGained (FocusChangeType) override { repaint(); }
    void focusLost (FocusChangeType) override   { repaint(); }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        struct Value final : juce::AccessibilityTextValueInterface
        {
            explicit Value (AbSwitch& s) : owner (s) {}
            bool isReadOnly() const override { return false; }
            juce::String getCurrentValueAsString() const override { return owner.slot == 0 ? "A" : "B"; }
            void setValueAsString (const juce::String& v) override { owner.choose (v.trim().equalsIgnoreCase ("B") ? 1 : 0); }
            AbSwitch& owner;
        };

        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::comboBox,
            juce::AccessibilityActions().addAction (juce::AccessibilityActionType::press, [this] { choose (1 - slot); }),
            juce::AccessibilityHandler::Interfaces { std::make_unique<Value> (*this) });
    }

private:
    int segmentAt (int x) const noexcept { return x < getWidth() / 2 ? 0 : 1; }

    void setHover (int h)
    {
        if (h == hover) return;
        hover = h;
        repaint();
    }

    void choose (int s)
    {
        if (s != slot && onSelect != nullptr)
            onSelect (s);
    }

    int slot = 0, hover = -1;
};

//==============================================================================
/**
    Reference status pill: LED + "REFERENCE · Stereo → Dual · −14.2 dBFS".
    The mode is "what the sidechain carries → what GOBO models"; the arrow is drawn as a
    vector so it never depends on a fallback font. The level has meter ballistics
    (instant rise, ~24 dB/s fall) and its text refreshes at ~6 Hz so it stays readable.
*/
class HeaderBar::ReferenceChip final : public juce::Component,
                                       public juce::SettableTooltipClient
{
public:
    ReferenceChip()
    {
        setTitle ("Reference");
        updateDescription();
    }

    /** modeTo is empty when there is nothing to map (a mono sidechain is simply "Mono"). */
    void update (bool isConnected, bool isActive, const juce::String& modeFrom, const juce::String& modeTo,
                 float levelDb, const juce::String& gateText)
    {
        const float lvl = std::isfinite (levelDb) ? juce::jlimit (-120.0f, 12.0f, levelDb) : -120.0f;
        shownLevel = lvl > shownLevel ? lvl : juce::jmax (lvl, shownLevel - 0.8f);

        bool changed = false;
        if (isConnected != connected || isActive != active || modeFrom != from || modeTo != to || gateText != gate)
        {
            connected = isConnected;
            active = isActive;
            from = modeFrom;
            to = modeTo;
            gate = gateText;
            updateTooltip();
            changed = true;
        }

        if (changed || ++textTick >= 5)
        {
            textTick = 0;
            const auto t = shownLevel <= -99.5f ? utf8 ("\xe2\x88\x92\xe2\x88\x9e dBFS")      // −∞ dBFS
                                                : signedText (shownLevel, 1) + " dBFS";
            if (t != level)
            {
                level = t;
                changed = true;
            }
        }

        if (changed)
        {
            updateDescription();
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        const float corner = r.getHeight() * 0.5f;
        g.setColour (theme::raised);
        g.fillRoundedRectangle (r, corner);
        g.setColour (connected ? theme::hairline : theme::warn);
        g.drawRoundedRectangle (r, corner, 1.0f);

        // 6 px level LED
        float x = r.getX() + 10.0f;
        const auto led = juce::Rectangle<float> (6.0f, 6.0f).withCentre ({ x + 3.0f, r.getCentreY() });
        if (! connected)
        {
            g.setColour (theme::warn);
            g.drawEllipse (led.reduced (0.5f), 1.0f);
        }
        else
        {
            g.setColour (active ? theme::amber : theme::lineStrong);
            g.fillEllipse (led);
        }
        x += 6.0f + 7.0f;

        const float right = r.getRight() - 10.0f;
        auto drawPart = [&] (const juce::String& s, const juce::Font& f, juce::Colour c)
        {
            const float w = juce::jmax (0.0f, juce::jmin (textWidth (f, s), right - x));
            g.setFont (f);
            g.setColour (c);
            g.drawText (s, juce::Rectangle<float> (x, r.getY(), w + 1.0f, r.getHeight()), juce::Justification::centredLeft, true);
            x += w;
        };

        const auto textFont = theme::ui (11.5f);
        const auto sep = " " + midDot() + " ";

        if (! connected)
        {
            drawPart ("NO REFERENCE", labelFont(), theme::warn);
            drawPart (sep + "sidechain empty", textFont, theme::textDim);
            return;
        }

        const auto valueFont = theme::mono (11.5f);
        drawPart ("REFERENCE", labelFont(), theme::textDim);
        drawPart (sep, textFont, theme::textFaint);

        // "Stereo → Dual"; when room is short, only what GOBO models is shown
        constexpr float arrowW = 14.0f;   // 3 px air, 8 px arrow, 3 px air
        const float room = right - x - textWidth (textFont, sep) - textWidth (valueFont, level);
        const bool mapped = to.isNotEmpty();
        const bool full = ! mapped || textWidth (textFont, from) + arrowW + textWidth (textFont, to) <= room;

        if (mapped && full)
        {
            drawPart (from, textFont, theme::text);
            const float cy = r.getCentreY() + 0.5f;
            juce::Path arrow;
            arrow.startNewSubPath (x + 3.0f, cy);
            arrow.lineTo (x + 11.0f, cy);
            arrow.startNewSubPath (x + 8.0f, cy - 3.0f);
            arrow.lineTo (x + 11.0f, cy);
            arrow.lineTo (x + 8.0f, cy + 3.0f);
            g.setColour (theme::textDim);
            g.strokePath (arrow, juce::PathStrokeType (1.1f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            x += arrowW;
            drawPart (to, textFont, theme::text);
        }
        else
        {
            drawPart (mapped ? to : from, textFont, theme::text);
        }

        drawPart (sep, textFont, theme::textFaint);
        drawPart (level, valueFont, active ? theme::text : theme::textDim);
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::staticText);
    }

private:
    void updateTooltip()
    {
        if (! connected)
            setTooltip ("NO REFERENCE\nThe sidechain carries no channels. Send the bleed source (beat, click, other mic) "
                        "to GOBO's sidechain, unprocessed and exactly as played.");
        else if (active)
            setTooltip ("Reference: " + modeWords() + "\nThe reference is above the Ref gate (" + gate
                        + "), so GOBO keeps learning the path.");
        else
            setTooltip ("Reference: " + modeWords() + "\nBelow the Ref gate (" + gate
                        + "): adaptation pauses and the learned path is kept.");
    }

    void updateDescription()
    {
        if (! connected)
            setDescription ("No reference: the sidechain is not connected");
        else
            setDescription (modeWords() + ", " + level + (active ? ", active" : ", below the gate"));
    }

    /** "Stereo sidechain, modelled as Dual" */
    juce::String modeWords() const
    {
        return to.isEmpty() ? from + " sidechain" : from + " sidechain, modelled as " + to;
    }

    bool connected = false, active = false;
    juce::String from, to, level, gate;
    float shownLevel = -120.0f;
    int textTick = 0;
};

//==============================================================================
/** "LATENCY" over "31.3 ms · 1504 smp", right-aligned. */
class HeaderBar::LatencyReadout final : public juce::Component,
                                        public juce::SettableTooltipClient
{
public:
    LatencyReadout()
    {
        setTitle ("Latency");
        setTooltip ("Latency reported to the host. It depends only on the sample rate and is compensated by your DAW.");
    }

    void setValue (const juce::String& v)
    {
        if (v == value) return;
        value = v;
        setDescription (v);
        repaint();
    }

    void paint (juce::Graphics& g) override
    {
        auto r = getLocalBounds();
        theme::drawSectionLabel (g, "Latency", r.removeFromTop (r.getHeight() / 2), juce::Justification::bottomRight);
        g.setColour (theme::text);
        g.setFont (theme::mono (11.5f));
        g.drawText (value, r, juce::Justification::centredRight, false);
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::staticText);
    }

private:
    juce::String value;
};

//==============================================================================
HeaderBar::HeaderBar (GoboAudioProcessor& p)
    : processor (p)
{
    using Glyph = HeaderButton::Glyph;
    prevButton   = std::make_unique<HeaderButton> (Glyph::previous, "Previous preset", juce::String(), false);
    nextButton   = std::make_unique<HeaderButton> (Glyph::next, "Next preset", juce::String(), false);
    copyButton   = std::make_unique<HeaderButton> (Glyph::copy, "Copy to other slot", juce::String(), true);
    undoButton   = std::make_unique<HeaderButton> (Glyph::undo, "Undo", juce::String(), true);
    redoButton   = std::make_unique<HeaderButton> (Glyph::redo, "Redo", juce::String(), true);
    bypassButton = std::make_unique<HeaderButton> (Glyph::none, "Bypass", "BYPASS", true);
    presetName   = std::make_unique<PresetNameButton>();
    abSwitch     = std::make_unique<AbSwitch>();
    refChip      = std::make_unique<ReferenceChip>();
    latency      = std::make_unique<LatencyReadout>();

    prevButton->setTooltip ("Previous preset");
    nextButton->setTooltip ("Next preset");
    prevButton->setDescription ("Load the previous preset");
    nextButton->setDescription ("Load the next preset");
    undoButton->setDescription ("Undo the last parameter change");
    redoButton->setDescription ("Redo the last undone change");

    prevButton->onClick = [this] { processor.getPresets().previous(); };
    nextButton->onClick = [this] { processor.getPresets().next(); };
    presetName->onClick = [this] { showPresetMenu(); };

    abSwitch->onSelect = [this] (int slot)
    {
        processor.selectAbSlot (slot);
        refreshAbState();
    };
    copyButton->setDescription ("Copy the current settings into the other A/B slot");
    copyButton->onClick = [this] { processor.copyAbSlotToOther(); };

    undoButton->onClick = [this] { processor.getUndoManager().undo(); refreshUndoState(); };
    redoButton->onClick = [this] { processor.getUndoManager().redo(); refreshUndoState(); };

    bypassButton->setClickingTogglesState (true);
    bypassButton->setDescription ("Bypass GOBO. Latency stays compensated, so the bypassed signal stays in time.");
    bypassButton->setTooltip ("Bypass\nLatency stays compensated, so the bypassed signal stays in time.");
    bypassAttachment = std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment> (processor.getAPVTS(), ids::bypass, *bypassButton);

    for (auto* c : std::initializer_list<juce::Component*> { prevButton.get(), presetName.get(), nextButton.get(), abSwitch.get(),
                                                            copyButton.get(), undoButton.get(), redoButton.get(),
                                                            refChip.get(), latency.get(), bypassButton.get() })
        addAndMakeVisible (c);

    // Tab order follows the visual order
    int order = 1;
    for (auto* c : std::initializer_list<juce::Component*> { prevButton.get(), presetName.get(), nextButton.get(), abSwitch.get(),
                                                            copyButton.get(), undoButton.get(), redoButton.get(), bypassButton.get() })
        c->setExplicitFocusOrder (order++);

    for (auto* param : processor.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param))
        {
            const auto& id = ranged->getParameterID();
            if (id != ids::bypass && id != ids::adaptMode && id != ids::refOffset)
                presetParams.push_back (ranged);
        }
    refGateParam = dynamic_cast<juce::RangedAudioParameter*> (processor.getAPVTS().getParameter (ids::refGate));

    setTitle ("GOBO header");
    refreshPresetDisplay();
    refreshUndoState();
    refreshAbState();
}

HeaderBar::~HeaderBar() = default;

//==============================================================================
void HeaderBar::resized()
{
    const int h = getHeight();
    const int ctrlH = 26;
    const int y = (h - ctrlH) / 2;

    // Wordmark: 18 px cap height, vertically centred, byline on the same baseline
    constexpr float capH = 18.0f;
    const float capTop = std::round (((float) h - capH) * 0.5f);
    float advance = 0.0f;
    wordmark = makeWordmark (capH, 2.7f, advance);
    wordmark.applyTransform (juce::AffineTransform::translation (14.0f, capTop));
    bylineBaseline = { 14.0f + advance + 8.0f, capTop + capH };

    const float bylineW = textWidth (theme::ui (10.5f), "by Szunio");
    separatorX = juce::roundToInt (bylineBaseline.x + bylineW) + 12;

    // Left: preset browser, A|B + copy, undo / redo
    int x = separatorX + 12;
    presetBox = { x, y, 216, ctrlH };
    auto box = presetBox;
    prevButton->setBounds (box.removeFromLeft (24));
    nextButton->setBounds (box.removeFromRight (24));
    presetName->setBounds (box);
    x = presetBox.getRight() + 10;

    abSwitch->setBounds (x, y, 52, ctrlH);     x += 52 + 4;
    copyButton->setBounds (x, y, 26, ctrlH);   x += 26 + 8;
    undoButton->setBounds (x, y, 26, ctrlH);   x += 26 + 2;
    redoButton->setBounds (x, y, 26, ctrlH);   x += 26 + 12;

    // Right: bypass, latency, and the reference chip takes the room in between
    const int right = getWidth() - 12;
    bypassButton->setBounds (right - 58, y, 58, ctrlH);
    latency->setBounds (bypassButton->getX() - 12 - 108, y - 1, 108, ctrlH + 2);
    refChip->setBounds (x, y, juce::jmax (0, latency->getX() - 10 - x), ctrlH);
}

void HeaderBar::paint (juce::Graphics& g)
{
    g.fillAll (theme::panel);
    g.setColour (theme::hairline);
    g.fillRect (0, getHeight() - 1, getWidth(), 1);

    g.setColour (theme::text);
    g.fillPath (wordmark);

    g.setColour (theme::textDim);
    g.setFont (theme::ui (10.5f));
    g.drawSingleLineText ("by Szunio", juce::roundToInt (bylineBaseline.x), juce::roundToInt (bylineBaseline.y));

    g.setColour (theme::hairline);
    g.fillRect (separatorX, 12, 1, getHeight() - 24);

    // preset frame with hairline dividers between < name >
    const auto frame = presetBox.toFloat().reduced (0.5f);
    g.setColour (theme::raised);
    g.fillRoundedRectangle (frame, 4.0f);
    g.setColour (theme::hairline);
    g.drawRoundedRectangle (frame, 4.0f, 1.0f);
    g.fillRect (prevButton->getRight(), presetBox.getY() + 6, 1, presetBox.getHeight() - 12);
    g.fillRect (nextButton->getX() - 1, presetBox.getY() + 6, 1, presetBox.getHeight() - 12);
}

//==============================================================================
void HeaderBar::setTelemetry (const GoboTelemetry& t)
{
    refreshPresetDisplay();
    refreshUndoState();
    refreshAbState();

    // Reference: what the sidechain carries, and what GOBO does with it
    const int scChannels = processor.getChannelCountOfBus (true, 1);
    juce::String from, to;
    if (scChannels >= 2)
    {
        from = "Stereo";
        to = t.refModeInEffect == 1 ? "Dual" : "Mono";
    }
    else
    {
        from = scChannels == 1 || t.refModeInEffect != 1 ? "Mono" : "Dual";
    }
    refChip->update (t.refConnected, t.refActive, from, to, t.refLevelDb,
                     refGateParam != nullptr ? refGateParam->getCurrentValueAsText() : juce::String());

    // Latency: the engine's figure once audio runs, the processor's before that
    const int samples = t.latencySamples > 0 ? t.latencySamples : processor.getLatencySamples();
    const double rate = t.sampleRate > 0.0 ? t.sampleRate : (processor.getSampleRate() > 0.0 ? processor.getSampleRate() : 48000.0);
    latency->setValue (juce::String (1000.0 * samples / rate, 1) + " ms " + midDot() + " " + juce::String (samples) + " smp");
}

void HeaderBar::refreshAbState()
{
    const int slot = processor.getAbSlot();
    abSwitch->setSlot (slot);

    const juce::String tip (slot == 0 ? "Copy A to B" : "Copy B to A");
    if (copyButton->getTooltip() != tip)
        copyButton->setTooltip (tip);
}

void HeaderBar::refreshUndoState()
{
    auto& um = processor.getUndoManager();
    const bool canUndo = um.canUndo(), canRedo = um.canRedo();
    undoButton->setEnabled (canUndo);
    redoButton->setEnabled (canRedo);

    const auto undoTip = canUndo && um.getUndoDescription().isNotEmpty() ? "Undo: " + um.getUndoDescription() : juce::String ("Undo");
    const auto redoTip = canRedo && um.getRedoDescription().isNotEmpty() ? "Redo: " + um.getRedoDescription() : juce::String ("Redo");
    if (undoButton->getTooltip() != undoTip) undoButton->setTooltip (undoTip);
    if (redoButton->getTooltip() != redoTip) redoButton->setTooltip (redoTip);
}

bool HeaderBar::isCurrentPresetModified() const
{
    auto& pm = processor.getPresets();
    if (pm.getNumPresets() == 0)
        return false;

    // A preset lists plain values; anything it does not list sits at its default. With no preset chosen
    // ("Default") every parameter is compared with its default.
    static const PresetManager::Preset defaults;
    const auto& preset = pm.getCurrentIndex() < 0 ? defaults : pm.getPreset (pm.getCurrentIndex());
    for (auto* param : presetParams)
    {
        float target = param->getDefaultValue();
        for (const auto& [id, value] : preset.values)
            if (id == param->getParameterID())
            {
                target = param->convertTo0to1 (value);
                break;
            }

        if (std::abs (param->getValue() - target) > 1.0e-3f)
            return true;
    }
    return false;
}

void HeaderBar::refreshPresetDisplay()
{
    auto& pm = processor.getPresets();
    const int count = pm.getNumPresets();
    const int index = pm.getCurrentIndex();
    const auto name = count == 0 ? juce::String ("No presets") : (index < 0 ? juce::String ("Default") : pm.getPreset (index).name);
    const bool modified = isCurrentPresetModified();

    if (index == shownPresetIndex && count == shownPresetCount && modified == shownPresetModified && name == shownPresetName)
        return;

    shownPresetIndex = index;
    shownPresetCount = count;
    shownPresetModified = modified;
    shownPresetName = name;

    presetName->setPreset (name, modified);
    prevButton->setEnabled (count > 1);
    nextButton->setEnabled (count > 1);

    juce::String tip;
    if (count > 0 && index < 0)
        tip << "Default settings" << (modified ? ", edited" : "") << ". Click for all presets.";
    else if (count > 0)
    {
        const auto& preset = pm.getPreset (index);
        tip << name << "\n";
        if (preset.note.isNotEmpty())
            tip << preset.note << "\n";
        tip << (preset.factory ? "Factory preset" : "User preset") << (modified ? ", edited" : "")
            << ". Click for all presets.";
    }
    presetName->setTooltip (tip);
}

//==============================================================================
void HeaderBar::showPresetMenu()
{
    auto& pm = processor.getPresets();
    const int current = pm.getCurrentIndex();
    const int numFactory = pm.getNumFactoryPresets();

    juce::PopupMenu menu;
    menu.setLookAndFeel (&getLookAndFeel());

    menu.addSectionHeader ("Factory");
    for (int i = 0; i < numFactory; ++i)
        menu.addItem (i + 1, pm.getPreset (i).name, true, i == current);

    menu.addSectionHeader ("User");
    if (pm.getNumPresets() == numFactory)
        menu.addItem (-1, "No user presets yet", false, false);
    for (int i = numFactory; i < pm.getNumPresets(); ++i)
        menu.addItem (i + 1, pm.getPreset (i).name, true, i == current);

    menu.addSeparator();
    menu.addItem (kSaveId, "Save preset" + ellipsis());
    const bool isUser = current >= numFactory && current < pm.getNumPresets();
    menu.addItem (kDeleteId, isUser ? "Delete \"" + pm.getPreset (current).name + "\"" + ellipsis() : juce::String ("Delete"), isUser);
    menu.addItem (kRevealId, "Show preset folder");

    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (presetName.get())
                                                  .withMinimumWidth (presetBox.getWidth())
                                                  .withItemThatMustBeVisible (juce::jmax (1, current + 1)),
                        [safe = juce::Component::SafePointer<HeaderBar> (this)] (int result)
                        {
                            if (safe != nullptr)
                                safe->handlePresetMenuResult (result);
                        });
}

void HeaderBar::handlePresetMenuResult (int result)
{
    auto& pm = processor.getPresets();
    if (result >= 1 && result <= pm.getNumPresets())
        pm.load (result - 1);
    else if (result == kSaveId)
        showSaveDialog();
    else if (result == kDeleteId)
        confirmDelete (pm.getCurrentIndex());
    else if (result == kRevealId)
    {
        const auto folder = PresetManager::getUserPresetFolder();
        if (folder.createDirectory())
            folder.revealToUser();
    }
    refreshPresetDisplay();
}

//==============================================================================
std::unique_ptr<juce::AlertWindow> HeaderBar::makeDialog (const juce::String& title, const juce::String& message)
{
    auto w = std::make_unique<juce::AlertWindow> (title, message, juce::MessageBoxIconType::NoIcon);
    w->setLookAndFeel (&getLookAndFeel());   // before adding fields, so the layout uses GOBO's look
    return w;
}

void HeaderBar::openDialog (std::unique_ptr<juce::AlertWindow> window, DialogCallback onResult)
{
    dialog = std::move (window);

    if (auto* host = getParentComponent())
    {
        host->addAndMakeVisible (*dialog);
        dialog->setCentrePosition (host->getLocalBounds().getCentre());
    }
    else
    {
        dialog->centreAroundComponent (this, dialog->getWidth(), dialog->getHeight());
        dialog->setVisible (true);
    }
    dialog->toFront (true);

    dialog->enterModalState (true, juce::ModalCallbackFunction::create (
        [safe = juce::Component::SafePointer<HeaderBar> (this), onResult] (int result)
        {
            if (safe == nullptr || safe->dialog == nullptr)
                return;

            // Keep the finished window alive for the callback, but free the slot so the
            // callback can open a follow-up dialog (e.g. "Replace preset?").
            auto finished = std::move (safe->dialog);
            finished->setVisible (false);
            onResult (result, *finished);
        }), false);

    if (auto* editor = dialog->getTextEditor ("name"))
    {
        editor->grabKeyboardFocus();
        editor->selectAll();
    }
}

void HeaderBar::showSaveDialog()
{
    auto& pm = processor.getPresets();
    const auto& current = pm.getPreset (pm.getCurrentIndex());
    const bool userSelected = pm.getCurrentIndex() >= 0 && ! current.factory;

    auto w = makeDialog ("Save preset", "Stores the current settings as a user preset.");
    w->addTextEditor ("name", userSelected ? current.name : juce::String(), "Name");
    w->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
    w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));

    openDialog (std::move (w), [this] (int result, juce::AlertWindow& window)
    {
        if (result == 1)
            savePreset (window.getTextEditorContents ("name"));
    });
}

void HeaderBar::savePreset (const juce::String& rawName)
{
    const auto name = rawName.trim();
    if (name.isEmpty())
        return;

    // Re-saving the current user preset updates it; overwriting a different one asks first.
    auto& pm = processor.getPresets();
    for (int i = pm.getNumFactoryPresets(); i < pm.getNumPresets(); ++i)
        if (pm.getPreset (i).name.equalsIgnoreCase (name) && i != pm.getCurrentIndex())
        {
            auto w = makeDialog ("Replace preset?", "A user preset named \"" + pm.getPreset (i).name + "\" already exists.");
            w->addButton ("Replace", 1, juce::KeyPress (juce::KeyPress::returnKey));
            w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
            openDialog (std::move (w), [this, name] (int result, juce::AlertWindow&)
            {
                if (result == 1)
                    writePreset (name);
            });
            return;
        }

    writePreset (name);
}

void HeaderBar::writePreset (const juce::String& name)
{
    if (! processor.getPresets().saveUser (name))
        showMessage ("Preset not saved", "GOBO could not write to " + PresetManager::getUserPresetFolder().getFullPathName() + ".");
    refreshPresetDisplay();
}

void HeaderBar::confirmDelete (int index)
{
    auto& pm = processor.getPresets();
    if (index < pm.getNumFactoryPresets() || index >= pm.getNumPresets())
        return;

    auto w = makeDialog ("Delete preset?", "\"" + pm.getPreset (index).name + "\" will be removed from disk.");
    w->addButton ("Delete", 1, juce::KeyPress (juce::KeyPress::returnKey));
    w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    openDialog (std::move (w), [this, index] (int result, juce::AlertWindow&)
    {
        if (result == 1)
        {
            processor.getPresets().deleteUser (index);
            refreshPresetDisplay();
        }
    });
}

void HeaderBar::showMessage (const juce::String& title, const juce::String& message)
{
    auto w = makeDialog (title, message);
    w->addButton ("OK", 0, juce::KeyPress (juce::KeyPress::returnKey), juce::KeyPress (juce::KeyPress::escapeKey));
    openDialog (std::move (w), [] (int, juce::AlertWindow&) {});
}
