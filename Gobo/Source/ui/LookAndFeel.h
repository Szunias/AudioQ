#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "Theme.h"

/**
    Flat, precise vector look: no skeuomorphic gradients, one value arc per
    knob, semantic colour only where it carries meaning.
*/
class PluginLookAndFeel : public juce::LookAndFeel_V4
{
public:
    PluginLookAndFeel()
    {
        setColour (juce::ResizableWindow::backgroundColourId, theme::bg);
        setColour (juce::Slider::textBoxTextColourId, theme::text);
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxHighlightColourId, theme::accent.withAlpha (0.35f));
        setColour (juce::Label::textColourId, theme::textDim);
        setColour (juce::Label::textWhenEditingColourId, theme::text);
        setColour (juce::Label::outlineWhenEditingColourId, theme::lineStrong);
        setColour (juce::Label::backgroundWhenEditingColourId, theme::bgDeep);
        setColour (juce::TextEditor::backgroundColourId, theme::bgDeep);
        setColour (juce::TextEditor::textColourId, theme::text);
        setColour (juce::TextEditor::highlightColourId, theme::accent.withAlpha (0.35f));
        setColour (juce::TextEditor::outlineColourId, theme::lineStrong);
        setColour (juce::TextEditor::focusedOutlineColourId, theme::accent);
        setColour (juce::CaretComponent::caretColourId, theme::accent);
        setColour (juce::ComboBox::backgroundColourId, theme::panelRaised);
        setColour (juce::ComboBox::textColourId, theme::text);
        setColour (juce::ComboBox::outlineColourId, theme::line);
        setColour (juce::ComboBox::arrowColourId, theme::textDim);
        setColour (juce::PopupMenu::backgroundColourId, theme::panelRaised);
        setColour (juce::PopupMenu::textColourId, theme::text);
        setColour (juce::PopupMenu::headerTextColourId, theme::textFaint);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, theme::accent.withAlpha (0.16f));
        setColour (juce::PopupMenu::highlightedTextColourId, theme::text);
        setColour (juce::TextButton::buttonColourId, theme::panelRaised);
        setColour (juce::TextButton::buttonOnColourId, theme::accent);
        setColour (juce::TextButton::textColourOffId, theme::textDim);
        setColour (juce::TextButton::textColourOnId, theme::bgDeep);
        setColour (juce::TooltipWindow::backgroundColourId, theme::panelRaised);
        setColour (juce::TooltipWindow::textColourId, theme::text);
        setColour (juce::TooltipWindow::outlineColourId, theme::lineStrong);
        setColour (juce::ScrollBar::thumbColourId, theme::lineStrong);
    }

    //==============================================================================
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float startAngle, float endAngle, juce::Slider& s) override
    {
        const auto bounds = juce::Rectangle<int> (x, y, w, h).toFloat();
        const float size  = juce::jmin (bounds.getWidth(), bounds.getHeight());
        const auto  r     = juce::Rectangle<float> (size, size).withCentre (bounds.getCentre()).reduced (2.0f);
        const float radius = r.getWidth() * 0.5f;
        const auto  c      = r.getCentre();
        const float track  = juce::jmax (2.0f, radius * 0.09f);
        const bool  enabled = s.isEnabled();
        const bool  hot     = s.isMouseOverOrDragging() && enabled;

        auto accent = s.findColour (juce::Slider::rotarySliderFillColourId);
        if (accent == juce::Colour()) accent = theme::accent;
        if (! enabled) accent = theme::textFaint;

        const float arcR = radius - track * 0.5f;

        // track
        juce::Path bgArc;
        bgArc.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, startAngle, endAngle, true);
        g.setColour (theme::line);
        g.strokePath (bgArc, juce::PathStrokeType (track, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // value arc, drawn from the "origin" (centre for bipolar parameters)
        const bool bipolar = (bool) s.getProperties().getWithDefault ("bipolar", false);
        const float originPos = bipolar ? 0.5f : 0.0f;
        const float a0 = startAngle + originPos * (endAngle - startAngle);
        const float a1 = startAngle + pos * (endAngle - startAngle);

        if (std::abs (a1 - a0) > 0.001f)
        {
            juce::Path valueArc;
            valueArc.addCentredArc (c.x, c.y, arcR, arcR, 0.0f, juce::jmin (a0, a1), juce::jmax (a0, a1), true);
            g.setColour (accent.withAlpha (hot ? 1.0f : 0.9f));
            g.strokePath (valueArc, juce::PathStrokeType (track, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        // body
        const float bodyR = arcR - track * 1.6f;
        g.setColour (hot ? theme::panelRaised.brighter (0.06f) : theme::panelRaised);
        g.fillEllipse (c.x - bodyR, c.y - bodyR, bodyR * 2.0f, bodyR * 2.0f);
        g.setColour (theme::lineStrong.withAlpha (0.7f));
        g.drawEllipse (c.x - bodyR, c.y - bodyR, bodyR * 2.0f, bodyR * 2.0f, 1.0f);

        // pointer
        const float pr0 = bodyR * 0.35f, pr1 = bodyR * 0.92f;
        const juce::Point<float> p0 (c.x + pr0 * std::sin (a1), c.y - pr0 * std::cos (a1));
        const juce::Point<float> p1 (c.x + pr1 * std::sin (a1), c.y - pr1 * std::cos (a1));
        g.setColour (enabled ? theme::text : theme::textFaint);
        g.drawLine ({ p0, p1 }, juce::jmax (1.5f, radius * 0.06f));
    }

    //==============================================================================
    juce::Label* createSliderTextBox (juce::Slider& s) override
    {
        auto* l = LookAndFeel_V4::createSliderTextBox (s);
        l->setFont (theme::font (12.0f));
        l->setColour (juce::Label::textColourId, theme::text);
        l->setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
        l->setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        l->setJustificationType (juce::Justification::centred);
        return l;
    }

    juce::Font getLabelFont (juce::Label& l) override
    {
        return l.getFont();
    }

    //==============================================================================
    void drawButtonBackground (juce::Graphics& g, juce::Button& b, const juce::Colour&,
                               bool over, bool down) override
    {
        auto r = b.getLocalBounds().toFloat().reduced (0.5f);
        const bool on = b.getToggleState();
        auto onColour = b.findColour (juce::TextButton::buttonOnColourId);

        juce::Colour fill = on ? onColour : theme::panelRaised;
        if (over && ! on) fill = fill.brighter (0.06f);
        if (down)         fill = fill.darker (0.1f);
        if (! b.isEnabled()) fill = fill.withMultipliedAlpha (0.5f);

        const float corner = 4.0f;
        g.setColour (fill);
        g.fillRoundedRectangle (r, corner);
        g.setColour (on ? onColour.brighter (0.1f) : theme::line);
        g.drawRoundedRectangle (r, corner, 1.0f);

        if (b.hasKeyboardFocus (true) && b.isShowing())
        {
            g.setColour (theme::accent.withAlpha (0.6f));
            g.drawRoundedRectangle (r.reduced (1.5f), corner, 1.0f);
        }
    }

    juce::Font getTextButtonFont (juce::TextButton&, int h) override
    {
        return theme::font (juce::jmin (13.0f, (float) h * 0.52f), true);
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& b, bool, bool) override
    {
        g.setFont (getTextButtonFont (b, b.getHeight()));
        const bool on = b.getToggleState();
        g.setColour ((on ? b.findColour (juce::TextButton::textColourOnId)
                         : b.findColour (juce::TextButton::textColourOffId)).withMultipliedAlpha (b.isEnabled() ? 1.0f : 0.5f));
        g.drawFittedText (b.getButtonText(), b.getLocalBounds().reduced (4, 0), juce::Justification::centred, 1);
    }

    //==============================================================================
    void drawComboBox (juce::Graphics& g, int w, int h, bool, int, int, int, int, juce::ComboBox& box) override
    {
        auto r = juce::Rectangle<float> (0, 0, (float) w, (float) h).reduced (0.5f);
        g.setColour (box.isMouseOver (true) ? theme::panelRaised.brighter (0.05f) : theme::panelRaised);
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (box.hasKeyboardFocus (true) ? theme::accent.withAlpha (0.6f) : theme::line);
        g.drawRoundedRectangle (r, 4.0f, 1.0f);

        juce::Path arrow;
        const float ax = (float) w - 14.0f, ay = (float) h * 0.5f;
        arrow.startNewSubPath (ax - 4.0f, ay - 2.0f);
        arrow.lineTo (ax, ay + 2.5f);
        arrow.lineTo (ax + 4.0f, ay - 2.0f);
        g.setColour (theme::textDim);
        g.strokePath (arrow, juce::PathStrokeType (1.4f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }

    juce::Font getComboBoxFont (juce::ComboBox&) override { return theme::font (13.0f); }

    void positionComboBoxText (juce::ComboBox& box, juce::Label& label) override
    {
        label.setBounds (8, 0, box.getWidth() - 26, box.getHeight());
        label.setFont (getComboBoxFont (box));
        label.setColour (juce::Label::textColourId, theme::text);
    }

    juce::Font getPopupMenuFont() override { return theme::font (13.5f); }

    void drawPopupMenuBackground (juce::Graphics& g, int w, int h) override
    {
        g.fillAll (theme::panelRaised);
        g.setColour (theme::lineStrong);
        g.drawRect (0, 0, w, h, 1);
    }

    //==============================================================================
    void drawTooltip (juce::Graphics& g, const juce::String& text, int w, int h) override
    {
        auto r = juce::Rectangle<float> (0, 0, (float) w, (float) h);
        g.setColour (theme::panelRaised);
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (theme::lineStrong);
        g.drawRoundedRectangle (r.reduced (0.5f), 4.0f, 1.0f);
        g.setColour (theme::text);
        g.setFont (theme::font (12.5f));
        g.drawFittedText (text, juce::Rectangle<int> (w, h).reduced (8, 4), juce::Justification::centredLeft, 6);
    }

    juce::Rectangle<int> getTooltipBounds (const juce::String& text, juce::Point<int> pos, juce::Rectangle<int> parent) override
    {
        const auto f = theme::font (12.5f);
        juce::GlyphArrangement ga;
        ga.addFittedText (f, text, 0, 0, 320.0f, 200.0f, juce::Justification::topLeft, 6);
        const auto bb = ga.getBoundingBox (0, -1, true);
        const int w = (int) std::ceil (juce::jmin (320.0f, bb.getWidth())) + 18;
        const int h = (int) std::ceil (bb.getHeight()) + 10;
        return juce::Rectangle<int> (pos.x > parent.getCentreX() ? pos.x - (w + 12) : pos.x + 18,
                                     pos.y > parent.getCentreY() ? pos.y - (h + 6) : pos.y + 6, w, h)
                   .constrainedWithin (parent);
    }
};
