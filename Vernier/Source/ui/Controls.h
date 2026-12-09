#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include "Theme.h"
#include <functional>
#include <memory>

/**
    VERNIER controls in the faceplate language: a knob with a printed scale and pointer, LED keys, segmented
    choice keys and a menu key. Every one can be re-bound to another parameter at run time (the band editor
    follows the selected band). Edits are host gestures; the undo history records them (ParamUndo).
*/
namespace vctl
{
inline juce::Point<float> onCircle (juce::Point<float> c, float r, float a) noexcept { return { c.x + r * std::sin (a), c.y - r * std::cos (a) }; }

/** Whether typed text names a value: a number or a note name (both carry a digit), or a word the parameter writes
    itself for the value it reads the text as ("inf" for a ratio, "centre" for the pan). Anything else is a slip the
    parsers would read as 0 (0 dB, 10 Hz): an entry naming no value keeps the value as it was. */
inline bool namesValue (const juce::RangedAudioParameter& p, const juce::String& typed)
{
    const auto t = typed.trim();
    const float v = p.getValueForText (t);
    if (t.isEmpty() || ! std::isfinite (v)) return false;
    if (t.containsAnyOf ("0123456789")) return true;
    const auto word = t.substring (0, 3);
    return word.length() == 3 && p.getText (v, 64).startsWithIgnoreCase (word);
}

/** Hooks around each edit a control makes of its parameter: onEditStart just before its gesture begins (it may end
    another edit holding the same parameter), onEdited after each value it writes, onEditEnd once its gesture has
    ended (always paired with onEditStart). The band panel carries an edit over to the other selected bands. */
struct EditHooks
{
    std::function<void()> onEditStart, onEdited, onEditEnd;

protected:
    void editStarts() { if (onEditStart) onEditStart(); }
    void edited() { if (onEdited) onEdited(); }
    void editEnds() { if (onEditEnd) onEditEnd(); }
};

//==============================================================================
/** Knob: label, printed 11-tick scale, pointer, value text. Drag (Shift fine), wheel, double-click = default,
    click the value to type one, arrows / Page / Home / End when focused. A run of wheel / key steps is one
    gesture (one undo step) until it pauses for a moment, the mouse leaves the knob or the focus goes. */
class Knob : public juce::Component, public juce::SettableTooltipClient, public EditHooks, private juce::Timer
{
public:
    explicit Knob (juce::String labelText, bool bipolarScale = false) : label (std::move (labelText)), bipolar (bipolarScale)
    {
        setWantsKeyboardFocus (true);
        setMouseClickGrabsKeyboardFocus (false);
        setRepaintsOnMouseActivity (true);
        editor.setJustification (juce::Justification::centred);
        editor.setFont (Theme::font (12.0f));
        editor.onReturnKey = [this] { commitText(); };
        editor.onEscapeKey = [this] { editor.setVisible (false); };
        editor.onFocusLost = [this] { commitText(); };
        addChildComponent (editor);
    }
    ~Knob() override
    {
        editor.setVisible (false);   // an unfinished entry is dropped: nothing is written from a destructor
        setParameter (nullptr);
    }

    void setParameter (juce::RangedAudioParameter* p)
    {
        if (p == param) return;
        commitText();   // a value being typed belongs to the parameter it was opened for
        endDrag();
        endSteps();
        attachment.reset();
        param = p;
        if (param != nullptr)
        {
            attachment = std::make_unique<juce::ParameterAttachment> (*param, [this] (float) { repaint(); }, nullptr);
            attachment->sendInitialUpdate();
            setTitle (param->getName (64));
        }
        repaint();
    }
    juce::RangedAudioParameter* getParameter() const noexcept { return param; }
    void setLabel (const juce::String& s) { label = s; repaint(); }
    void setDimmed (bool d) { dimmed = d; repaint(); }
    /** Wheel / key steps join into one gesture until they pause (the default). Off: each step is an edit of its own,
        so an undo step opened around each edit (EditHooks) never stays open between two events. */
    void setStepsJoin (bool join) { if (join != joinSteps) { endSteps(); joinSteps = join; } }
    /** Values (plain units) marked as major ticks on the scale. A drag that comes within `snap` (plain units) of
        one stops on it, unless Shift is held. */
    void setDetents (std::vector<float> plainValues, float snap) { detents = std::move (plainValues); detentSnap = snap; repaint(); }

    void resized() override { editor.setBounds (valueArea().toNearestInt().expanded (2, 1)); }
    /** Disabled (setEnabled): drawn dimmed and left alone by the mouse and the keys. */
    void enablementChanged() override { endDrag(); endSteps(); repaint(); }

    void paint (juce::Graphics& g) override
    {
        const auto c = centre();
        const float r = radius();
        const bool hot = isMouseOverOrDragging() || dragging;
        const float alpha = dimmed || param == nullptr || ! isEnabled() ? 0.35f : 1.0f;
        const float norm = param != nullptr ? param->getValue() : 0.5f;
        constexpr float a0 = -0.75f * 3.14159265f, a1 = 0.75f * 3.14159265f;

        auto tick = [&] (float atNorm, bool major)
        {
            const float a = a0 + (a1 - a0) * atNorm;
            g.setColour ((major || hot ? Theme::textDim : Theme::textFaint).withMultipliedAlpha (alpha));
            g.drawLine (juce::Line<float> (onCircle (c, r + 2.0f, a), onCircle (c, r + (major ? 6.0f : 4.0f), a)), 1.1f);
        };
        for (int k = 0; k <= 10; ++k)
            tick ((float) k / 10.0f, k == 0 || k == 10 || (bipolar && k == 5));
        if (param != nullptr)
            for (const float d : detents) tick (param->convertTo0to1 (d), true);
        const auto cap = juce::Rectangle<float> (2.0f * (r - 2.0f), 2.0f * (r - 2.0f)).withCentre (c);
        g.setGradientFill (juce::ColourGradient::vertical (Theme::bg3, cap.getY(), Theme::bg2.darker (0.15f), cap.getBottom()));
        g.fillEllipse (cap);
        g.setColour (juce::Colours::black.withAlpha (0.5f));
        g.drawEllipse (cap, 1.0f);
        const float a = a0 + (a1 - a0) * norm;
        g.setColour (Theme::text.withMultipliedAlpha (alpha));
        g.drawLine (juce::Line<float> (onCircle (c, (r - 2.0f) * 0.25f, a), onCircle (c, (r - 2.0f) * 0.88f, a)), 2.2f);
        if (hasKeyboardFocus (false))
        {
            g.setColour (Theme::lamp.withAlpha (0.7f));
            g.drawEllipse (cap.expanded (9.0f), 1.0f);
        }

        g.setFont (Theme::caps (9.0f, 0.08f));
        g.setColour (Theme::textDim.withMultipliedAlpha (alpha));
        g.drawText (label, labelArea(), juce::Justification::centred, false);
        if (! editor.isVisible())
        {
            g.setFont (Theme::font (11.5f));
            g.setColour ((hot ? Theme::text : Theme::text.withAlpha (0.88f)).withMultipliedAlpha (alpha));
            g.drawText (param != nullptr ? param->getCurrentValueAsText() : juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x94")),
                        valueArea(), juce::Justification::centred, false);
        }
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (param == nullptr || ! isEnabled() || e.mods.isPopupMenu()) return;
        endSteps();
        if (valueArea().contains (e.position) && e.getNumberOfClicks() == 1 && ! e.mods.isAnyModifierKeyDown())
        {
            pendingText = true;   // a click on the value types one (unless it turns into a drag)
        }
        anchorDrag (e);
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (param == nullptr || attachment == nullptr || ! isEnabled()) return;
        if (e.mods.isShiftDown() != dragFine) anchorDrag (e);   // Shift pressed / released: on from here at the new rate, no jump
        const float d = (e.position.x - dragStartX) - (e.position.y - dragStartY);
        if (! dragging && std::abs (d) < 3.0f) return;
        pendingText = false;
        if (! dragging)
        {
            editStarts();
            if (attachment == nullptr) { editEnds(); return; }
            attachment->beginGesture();
            dragging = true;
        }
        const float range = dragFine ? 1500.0f : 180.0f;
        float plain = param->convertFrom0to1 (juce::jlimit (0.0f, 1.0f, dragStartValue + d / range));
        if (! dragFine)
            for (const float detent : detents)
                if (std::abs (plain - detent) <= detentSnap) plain = detent;
        attachment->setValueAsPartOfGesture (plain);
        edited();
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        endDrag();
        if (pendingText) { pendingText = false; showEditor(); }
    }

    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        if (param == nullptr || attachment == nullptr || ! isEnabled() || valueArea().contains (e.position)) return;
        editor.setVisible (false);
        pendingText = false;
        setComplete (param->convertFrom0to1 (param->getDefaultValue()));
    }

    /** A run of wheel steps needs the mouse here: leaving ends it (and its gesture), before the mouse can start
        another edit of the parameter elsewhere (a node drag on the display). */
    void mouseExit (const juce::MouseEvent&) override { endSteps(); }
    /** A run of key steps ends when the keys go elsewhere. */
    void focusLost (FocusChangeType) override { endSteps(); repaint(); }

    void mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override
    {
        if (param == nullptr || attachment == nullptr || dragging || ! isEnabled()) return;
        const float d = (std::abs (w.deltaX) > std::abs (w.deltaY) ? -w.deltaX : w.deltaY) * (w.isReversed ? -1.0f : 1.0f);
        stepTo (param->getValue() + d * (e.mods.isShiftDown() ? 0.01f : 0.06f));
    }

    bool keyPressed (const juce::KeyPress& k) override
    {
        if (param == nullptr || attachment == nullptr || dragging || ! isEnabled()) return false;
        const float step = k.getModifiers().isShiftDown() ? 0.002f : 0.01f;
        float v = param->getValue();
        const int code = k.getKeyCode();
        if (code == juce::KeyPress::upKey || code == juce::KeyPress::rightKey) v += step;
        else if (code == juce::KeyPress::downKey || code == juce::KeyPress::leftKey) v -= step;
        else if (code == juce::KeyPress::pageUpKey) v += 0.1f;
        else if (code == juce::KeyPress::pageDownKey) v -= 0.1f;
        else if (code == juce::KeyPress::homeKey) v = 0.0f;
        else if (code == juce::KeyPress::endKey) v = 1.0f;
        else if (code == juce::KeyPress::returnKey) { showEditor(); return true; }
        else return false;
        stepTo (v);
        return true;
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::slider,
            juce::AccessibilityActions {}, juce::AccessibilityHandler::Interfaces { std::make_unique<Value> (*this) });
    }

private:
    struct Value : public juce::AccessibilityValueInterface
    {
        explicit Value (Knob& k) : knob (k) {}
        bool isReadOnly() const override { return knob.param == nullptr || ! knob.isEnabled(); }
        double getCurrentValue() const override { return knob.param != nullptr ? knob.param->getValue() : 0.0; }
        juce::String getCurrentValueAsString() const override { return knob.param != nullptr ? knob.param->getCurrentValueAsText() : juce::String(); }
        void setValue (double v) override { if (knob.attachment && ! isReadOnly()) knob.setComplete (knob.param->convertFrom0to1 ((float) v)); }
        void setValueAsString (const juce::String& s) override
        {
            if (knob.attachment && ! isReadOnly() && namesValue (*knob.param, s))
                knob.setComplete (knob.param->convertFrom0to1 (knob.param->getValueForText (s)));
        }
        AccessibleValueRange getRange() const override { return { { 0.0, 1.0 }, 0.01 }; }
        Knob& knob;
    };

    juce::Point<float> centre() const { return { (float) getWidth() * 0.5f, 14.0f + radius() + 4.0f }; }
    float radius() const { return juce::jmin ((float) getWidth() * 0.5f - 8.0f, ((float) getHeight() - 40.0f) * 0.5f - 6.0f); }
    juce::Rectangle<float> labelArea() const { return { 0.0f, 0.0f, (float) getWidth(), 12.0f }; }
    juce::Rectangle<float> valueArea() const { return { 0.0f, (float) getHeight() - 16.0f, (float) getWidth(), 15.0f }; }

    void showEditor()
    {
        if (param == nullptr) return;
        editor.setText (param->getCurrentValueAsText(), false);
        editor.setVisible (true);
        editor.grabKeyboardFocus();
        editor.selectAll();
    }
    void commitText()
    {
        if (! editor.isVisible()) return;
        editor.setVisible (false);
        if (param != nullptr && attachment != nullptr && namesValue (*param, editor.getText()))
            setComplete (param->convertFrom0to1 (param->getValueForText (editor.getText())));
        repaint();
    }
    void anchorDrag (const juce::MouseEvent& e)
    {
        dragStartValue = param->getValue();
        dragStartX = e.position.x;
        dragStartY = e.position.y;
        dragFine = e.mods.isShiftDown();
    }
    void endDrag()
    {
        if (! dragging) return;
        dragging = false;
        if (attachment != nullptr) attachment->endGesture();
        editEnds();
    }
    /** A wheel notch or key step: opens the steps' gesture, which closes once they pause (or on any other edit);
        with setStepsJoin (false) a complete edit of its own. */
    void stepTo (float normalised)
    {
        const float plain = param->convertFrom0to1 (juce::jlimit (0.0f, 1.0f, normalised));
        if (! joinSteps) { setComplete (plain); return; }
        if (! stepping)
        {
            editStarts();   // (the hook may change what this knob is bound to: the attachment is checked after it)
            if (attachment == nullptr) { editEnds(); return; }
            attachment->beginGesture();
            stepping = true;
        }
        attachment->setValueAsPartOfGesture (plain);
        edited();
        startTimer (400);
    }
    void endSteps()
    {
        stopTimer();
        if (! stepping) return;
        stepping = false;
        if (attachment != nullptr) attachment->endGesture();
        editEnds();
    }
    void timerCallback() override { endSteps(); }
    void setComplete (float plain)
    {
        endSteps();
        editStarts();
        if (attachment != nullptr)
        {
            attachment->setValueAsCompleteGesture (plain);
            edited();
        }
        editEnds();
    }

    juce::String label;
    bool bipolar = false, dimmed = false, dragging = false, dragFine = false, stepping = false, pendingText = false, joinSteps = true;
    float dragStartValue = 0.0f, dragStartX = 0.0f, dragStartY = 0.0f;
    std::vector<float> detents;
    float detentSnap = 0.0f;
    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;
    juce::TextEditor editor;
};

//==============================================================================
/** LED key bound to a bool parameter (or to a callback when no parameter is set). Disabled, its LED is dimmed. */
class LedKey : public juce::Button, public EditHooks
{
public:
    explicit LedKey (const juce::String& legend) : juce::Button (legend)
    {
        setClickingTogglesState (false);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTitle (legend);
    }
    ~LedKey() override { attachment.reset(); }

    void setParameter (juce::RangedAudioParameter* p)
    {
        attachment.reset();
        param = p;
        if (param != nullptr)
            attachment = std::make_unique<juce::ParameterAttachment> (*param, [this] (float v) { setToggleState (v > 0.5f, juce::dontSendNotification); repaint(); }, nullptr);
        if (attachment) attachment->sendInitialUpdate();
    }
    void setLedColour (juce::Colour c) { led = c; repaint(); }

    using juce::Button::clicked;
    void clicked() override
    {
        if (attachment != nullptr)
        {
            editStarts();
            attachment->setValueAsCompleteGesture (getToggleState() ? 0.0f : 1.0f);
            edited();
            editEnds();
        }
        else if (onToggle) onToggle();
    }
    std::function<void()> onToggle;

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool enabled = isEnabled();
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, Theme::keyRadius, enabled);
        Theme::led (g, { r.getX() + 11.0f, r.getCentreY() }, 6.0f, led, getToggleState() ? (enabled ? 1.0f : 0.35f) : 0.0f);
        g.setFont (Theme::caps (9.5f, 0.08f));
        g.setColour (! enabled ? Theme::textFaint : (getToggleState() || over ? Theme::text : Theme::textDim));
        g.drawText (getButtonText(), r.withTrimmedLeft (20.0f).withTrimmedRight (4.0f), juce::Justification::centredLeft, false);
    }

private:
    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;
    juce::Colour led { Theme::lamp };
};

//==============================================================================
/** A row of keys for a choice parameter (or a plain index with onChange): the selected key's LED is lit. */
class ChoiceKeys : public juce::Component, public EditHooks
{
public:
    explicit ChoiceKeys (juce::StringArray legends) : names (std::move (legends))
    {
        setTitle ("Choice");
        setWantsKeyboardFocus (false);
    }
    ~ChoiceKeys() override { attachment.reset(); }

    void setParameter (juce::RangedAudioParameter* p)
    {
        attachment.reset();
        param = p;
        if (param != nullptr)
        {
            attachment = std::make_unique<juce::ParameterAttachment> (*param, [this] (float v) { selected = (int) std::lround (v); repaint(); }, nullptr);
            attachment->sendInitialUpdate();
            setTitle (param->getName (64));
        }
        repaint();
    }
    void setSelected (int i) { selected = i; repaint(); }
    int getSelected() const noexcept { return selected; }
    std::function<void (int)> onChange;

    void paint (juce::Graphics& g) override
    {
        for (int i = 0; i < names.size(); ++i)
        {
            const auto r = keyArea (i);
            const bool over = hover == i;
            const auto face = Theme::key (g, r, over, false, Theme::keyRadius, isEnabled());
            const bool on = i == selected;
            g.setFont (Theme::caps (9.0f, 0.06f));
            g.setColour (on ? Theme::text : (over ? Theme::text.withAlpha (0.85f) : Theme::textDim));
            g.drawText (names[i], face.withTrimmedBottom (4.0f), juce::Justification::centred, false);
            g.setColour (on ? Theme::lamp : Theme::bg0.withAlpha (0.8f));
            g.fillRect (juce::Rectangle<float> (face.getX() + 6.0f, face.getBottom() - 4.0f, face.getWidth() - 12.0f, 2.0f));
        }
    }
    void mouseMove (const juce::MouseEvent& e) override { const int h = indexAt (e.position); if (h != hover) { hover = h; repaint(); } }
    void mouseExit (const juce::MouseEvent&) override { hover = -1; repaint(); }
    void mouseUp (const juce::MouseEvent& e) override
    {
        const int i = indexAt (e.position);
        if (i < 0 || ! isEnabled()) return;
        if (attachment != nullptr)
        {
            editStarts();
            attachment->setValueAsCompleteGesture ((float) i);
            edited();
            editEnds();
        }
        else { selected = i; repaint(); }
        if (onChange) onChange (i);
    }

private:
    juce::Rectangle<float> keyArea (int i) const
    {
        const float gap = 3.0f, w = ((float) getWidth() - gap * (float) (names.size() - 1)) / (float) names.size();
        return { (float) i * (w + gap), 0.0f, w, (float) getHeight() };
    }
    int indexAt (juce::Point<float> p) const
    {
        for (int i = 0; i < names.size(); ++i) if (keyArea (i).contains (p)) return i;
        return -1;
    }

    juce::StringArray names;
    int selected = 0, hover = -1;
    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;
};

//==============================================================================
/** A key that shows a choice parameter's current value and opens a menu of its choices. */
class MenuKey : public juce::Button, public EditHooks
{
public:
    explicit MenuKey (juce::String caption) : juce::Button (caption), legend (std::move (caption))
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }
    ~MenuKey() override { attachment.reset(); }

    void setParameter (juce::RangedAudioParameter* p, juce::StringArray choices)
    {
        attachment.reset();
        param = p;
        items = std::move (choices);
        if (param != nullptr)
        {
            attachment = std::make_unique<juce::ParameterAttachment> (*param, [this] (float v) { current = (int) std::lround (v); repaint(); }, nullptr);
            attachment->sendInitialUpdate();
            setTitle (param->getName (64));
        }
        repaint();
    }
    void setItemEnabled (std::function<bool (int)> f) { itemEnabled = std::move (f); }
    void setText (const juce::String& s) { overrideText = s; repaint(); }

    using juce::Button::clicked;
    void clicked() override
    {
        if (param == nullptr && ! onMenu) return;
        if (onMenu) { onMenu(); return; }
        juce::PopupMenu m;
        for (int i = 0; i < items.size(); ++i)
            m.addItem (i + 1, items[i], ! itemEnabled || itemEnabled (i), i == current);
        m.setLookAndFeel (&getLookAndFeel());   // (a menu window does not take its look from its target)
        juce::Component::SafePointer<MenuKey> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this), [safe] (int r)
        {
            if (safe == nullptr || r <= 0 || safe->attachment == nullptr) return;
            safe->editStarts();
            safe->attachment->setValueAsCompleteGesture ((float) (r - 1));
            safe->edited();
            safe->editEnds();
        });
    }
    std::function<void()> onMenu;

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool enabled = isEnabled() && (param != nullptr || onMenu);
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, Theme::keyRadius, enabled);
        if (legend.isNotEmpty())
        {
            g.setFont (Theme::caps (8.5f, 0.06f));
            g.setColour (Theme::textDim);
            g.drawText (legend, r.withTrimmedLeft (8.0f).withHeight (r.getHeight() * 0.5f).translated (0.0f, 2.0f), juce::Justification::centredLeft, false);
        }
        const juce::String value = overrideText.isNotEmpty() ? overrideText : (param != nullptr && current >= 0 && current < items.size() ? items[current] : juce::String());
        g.setFont (Theme::font (11.5f, true));
        g.setColour (enabled ? (over ? Theme::text : Theme::text.withAlpha (0.9f)) : Theme::textFaint);
        const auto valueRow = legend.isNotEmpty() ? r.withTrimmedTop (r.getHeight() * 0.45f) : r;
        g.drawText (value, valueRow.withTrimmedLeft (8.0f).withTrimmedRight (16.0f), juce::Justification::centredLeft, true);
        juce::Path chevron;
        const auto cv = juce::Point<float> (r.getRight() - 10.0f, r.getCentreY() + 0.5f);
        chevron.startNewSubPath (cv.x - 3.0f, cv.y - 1.5f);
        chevron.lineTo (cv.x, cv.y + 1.5f);
        chevron.lineTo (cv.x + 3.0f, cv.y - 1.5f);
        g.setColour (Theme::textDim);
        g.strokePath (chevron, juce::PathStrokeType (1.3f));
    }

private:
    juce::String legend, overrideText;
    juce::StringArray items;
    int current = 0;
    std::function<bool (int)> itemEnabled;
    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::ParameterAttachment> attachment;
};

//==============================================================================
/** Plain text key (actions). */
class TextKey : public juce::Button
{
public:
    explicit TextKey (const juce::String& legend) : juce::Button (legend)
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTitle (legend);
    }
    void setLit (bool l) { if (l != lit) { lit = l; repaint(); } }
    bool isLit() const noexcept { return lit; }
    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const bool enabled = isEnabled();
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down, Theme::keyRadius, enabled);
        g.setFont (Theme::caps (9.5f, 0.08f));
        g.setColour (! enabled ? Theme::textFaint : (lit ? Theme::lamp : (over ? Theme::text : Theme::text.withAlpha (0.88f))));
        g.drawText (getButtonText(), r, juce::Justification::centred, false);
    }
private:
    bool lit = false;
};

//==============================================================================
/** A text key that tells a click from a hold: onPress as it goes down, onRelease (held) as it comes up, `held` when
    it was down for longer than kHoldMs. A click from the keyboard or an accessibility client is a short one. */
class HoldKey : public TextKey
{
public:
    using TextKey::TextKey;
    static constexpr double kHoldMs = 300.0;
    std::function<void()> onPress;
    std::function<void (bool held)> onRelease;

    void mouseDown (const juce::MouseEvent& e) override
    {
        TextKey::mouseDown (e);
        if (! isDown()) return;   // (disabled)
        pressedAt = juce::Time::getMillisecondCounterHiRes();
        if (onPress) onPress();
    }
    void mouseUp (const juce::MouseEvent& e) override
    {
        TextKey::mouseUp (e);
        if (pressedAt < 0.0) return;
        const bool held = juce::Time::getMillisecondCounterHiRes() - pressedAt > kHoldMs;
        pressedAt = -1.0;
        if (onRelease) onRelease (held);
    }
    using juce::Button::clicked;
    void clicked() override
    {
        if (pressedAt >= 0.0) return;   // a mouse press: its release decides (mouseUp, after this)
        if (onPress) onPress();
        if (onRelease) onRelease (false);
    }

private:
    double pressedAt = -1.0;
};
} // namespace vctl
