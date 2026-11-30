#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "Theme.h"

/**
    GOBO look: flat, precise vector drawing. A 270-degree arc knob with a 2 px
    hairline track and a 2 px value arc, segmented pills, calm buttons. Colour
    carries meaning only (amber = bleed/model, cyan = clean output).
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
        setColour (juce::Slider::textBoxHighlightColourId, theme::amber.withAlpha (0.35f));
        setColour (juce::Slider::rotarySliderFillColourId, theme::text);
        setColour (juce::Label::textColourId, theme::textDim);
        setColour (juce::Label::textWhenEditingColourId, theme::text);
        setColour (juce::Label::outlineWhenEditingColourId, theme::lineStrong);
        setColour (juce::Label::backgroundWhenEditingColourId, theme::plotBg);
        setColour (juce::TextEditor::backgroundColourId, theme::plotBg);
        setColour (juce::TextEditor::textColourId, theme::text);
        setColour (juce::TextEditor::highlightColourId, theme::amber.withAlpha (0.35f));
        setColour (juce::TextEditor::outlineColourId, theme::lineStrong);
        setColour (juce::TextEditor::focusedOutlineColourId, theme::amber);
        setColour (juce::CaretComponent::caretColourId, theme::amber);
        setColour (juce::ComboBox::backgroundColourId, theme::raised);
        setColour (juce::ComboBox::textColourId, theme::text);
        setColour (juce::ComboBox::outlineColourId, theme::hairline);
        setColour (juce::ComboBox::arrowColourId, theme::textDim);
        setColour (juce::PopupMenu::backgroundColourId, theme::raised);
        setColour (juce::PopupMenu::textColourId, theme::text);
        setColour (juce::PopupMenu::headerTextColourId, theme::textDim);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, theme::amber.withAlpha (0.16f));
        setColour (juce::PopupMenu::highlightedTextColourId, theme::text);
        setColour (juce::TextButton::buttonColourId, theme::raised);
        setColour (juce::TextButton::buttonOnColourId, theme::amber);
        setColour (juce::TextButton::textColourOffId, theme::text);
        setColour (juce::TextButton::textColourOnId, theme::plotBg);
        setColour (juce::TooltipWindow::backgroundColourId, theme::raised);
        setColour (juce::TooltipWindow::textColourId, theme::text);
        setColour (juce::TooltipWindow::outlineColourId, theme::lineStrong);
        setColour (juce::ScrollBar::thumbColourId, theme::lineStrong);
        setColour (juce::AlertWindow::backgroundColourId, theme::panel);
        setColour (juce::AlertWindow::textColourId, theme::text);
        setColour (juce::AlertWindow::outlineColourId, theme::hairline);
    }

    //==============================================================================
    void drawRotarySlider (juce::Graphics& g, int x, int y, int w, int h, float pos,
                           float startAngle, float endAngle, juce::Slider& s) override
    {
        const auto bounds = juce::Rectangle<int> (x, y, w, h).toFloat();
        const float size  = juce::jmin (bounds.getWidth(), bounds.getHeight());
        const auto  r     = juce::Rectangle<float> (size, size).withCentre (bounds.getCentre()).reduced (3.0f);
        const float radius = r.getWidth() * 0.5f;
        const auto  c      = r.getCentre();
        const bool  enabled = s.isEnabled();
        const bool  hot     = enabled && (s.isMouseOverOrDragging() || s.hasKeyboardFocus (false));
        const float stroke  = juce::jmax (2.0f, radius * 0.06f);

        auto valueColour = s.findColour (juce::Slider::rotarySliderFillColourId);
        if (! enabled) valueColour = theme::textFaint;

        // track
        juce::Path track;
        track.addCentredArc (c.x, c.y, radius, radius, 0.0f, startAngle, endAngle, true);
        g.setColour (hot ? theme::lineStrong : theme::hairline);
        g.strokePath (track, juce::PathStrokeType (stroke, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // value arc from the origin (centre for bipolar parameters)
        const bool bipolar = (bool) s.getProperties().getWithDefault ("bipolar", false);
        const float a0 = startAngle + (bipolar ? 0.5f : 0.0f) * (endAngle - startAngle);
        const float a1 = startAngle + pos * (endAngle - startAngle);
        if (std::abs (a1 - a0) > 0.002f)
        {
            juce::Path arc;
            arc.addCentredArc (c.x, c.y, radius, radius, 0.0f, juce::jmin (a0, a1), juce::jmax (a0, a1), true);
            g.setColour (valueColour);
            g.strokePath (arc, juce::PathStrokeType (stroke, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        // body + pointer
        const float bodyR = radius * 0.72f;
        g.setColour (hot ? theme::raised.brighter (0.07f) : theme::raised);
        g.fillEllipse (c.x - bodyR, c.y - bodyR, bodyR * 2.0f, bodyR * 2.0f);
        g.setColour (theme::hairline);
        g.drawEllipse (c.x - bodyR, c.y - bodyR, bodyR * 2.0f, bodyR * 2.0f, 1.0f);

        const juce::Point<float> p0 (c.x + bodyR * 0.30f * std::sin (a1), c.y - bodyR * 0.30f * std::cos (a1));
        const juce::Point<float> p1 (c.x + bodyR * 0.86f * std::sin (a1), c.y - bodyR * 0.86f * std::cos (a1));
        g.setColour (enabled ? theme::text : theme::textFaint);
        g.drawLine ({ p0, p1 }, juce::jmax (1.6f, stroke * 0.9f));
    }

    //==============================================================================
    void drawButtonBackground (juce::Graphics& g, juce::Button& b, const juce::Colour&, bool over, bool down) override
    {
        auto r = b.getLocalBounds().toFloat().reduced (0.5f);
        const bool on = b.getToggleState();
        const auto onColour = b.findColour (juce::TextButton::buttonOnColourId);

        auto fill = on ? onColour : b.findColour (juce::TextButton::buttonColourId);
        if (over && ! on) fill = fill.brighter (0.06f);
        if (down)         fill = fill.darker (0.12f);
        if (! b.isEnabled()) fill = fill.withMultipliedAlpha (0.5f);

        const float corner = (float) b.getProperties().getWithDefault ("corner", 4.0);
        g.setColour (fill);
        g.fillRoundedRectangle (r, corner);
        g.setColour (on ? onColour.brighter (0.15f) : theme::hairline);
        g.drawRoundedRectangle (r, corner, 1.0f);

        if (b.hasKeyboardFocus (true))
        {
            g.setColour (theme::amber.withAlpha (0.7f));
            g.drawRoundedRectangle (r.reduced (1.5f), corner, 1.0f);
        }
    }

    juce::Font getTextButtonFont (juce::TextButton&, int h) override
    {
        return theme::ui (juce::jmin (12.5f, (float) h * 0.5f), true);
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& b, bool, bool) override
    {
        g.setFont (getTextButtonFont (b, b.getHeight()));
        const bool on = b.getToggleState();
        g.setColour ((on ? b.findColour (juce::TextButton::textColourOnId)
                         : b.findColour (juce::TextButton::textColourOffId)).withMultipliedAlpha (b.isEnabled() ? 1.0f : 0.45f));
        g.drawFittedText (b.getButtonText(), b.getLocalBounds().reduced (4, 0), juce::Justification::centred, 1);
    }

    //==============================================================================
    void drawComboBox (juce::Graphics& g, int w, int h, bool, int, int, int, int, juce::ComboBox& box) override
    {
        auto r = juce::Rectangle<float> (0, 0, (float) w, (float) h).reduced (0.5f);
        g.setColour (box.isMouseOver (true) ? theme::raised.brighter (0.05f) : theme::raised);
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (box.hasKeyboardFocus (true) ? theme::amber.withAlpha (0.6f) : theme::hairline);
        g.drawRoundedRectangle (r, 4.0f, 1.0f);

        juce::Path arrow;
        const float ax = (float) w - 13.0f, ay = (float) h * 0.5f;
        arrow.startNewSubPath (ax - 3.5f, ay - 1.8f);
        arrow.lineTo (ax, ay + 2.2f);
        arrow.lineTo (ax + 3.5f, ay - 1.8f);
        g.setColour (theme::textDim);
        g.strokePath (arrow, juce::PathStrokeType (1.4f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }

    juce::Font getComboBoxFont (juce::ComboBox&) override { return theme::ui (12.5f); }

    void positionComboBoxText (juce::ComboBox& box, juce::Label& label) override
    {
        label.setBounds (8, 0, box.getWidth() - 24, box.getHeight());
        label.setFont (getComboBoxFont (box));
        label.setColour (juce::Label::textColourId, theme::text);
    }

    juce::Font getPopupMenuFont() override { return theme::ui (13.0f); }

    void drawPopupMenuBackground (juce::Graphics& g, int w, int h) override
    {
        g.fillAll (theme::raised);
        g.setColour (theme::lineStrong);
        g.drawRect (0, 0, w, h, 1);
    }

    //==============================================================================
    juce::Label* createSliderTextBox (juce::Slider& s) override
    {
        auto* l = LookAndFeel_V4::createSliderTextBox (s);
        l->setFont (theme::mono (12.0f));
        l->setColour (juce::Label::textColourId, theme::text);
        l->setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
        l->setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        l->setJustificationType (juce::Justification::centred);
        return l;
    }

    void drawTooltip (juce::Graphics& g, const juce::String& text, int w, int h) override
    {
        auto r = juce::Rectangle<float> (0, 0, (float) w, (float) h);
        g.setColour (theme::raised);
        g.fillRoundedRectangle (r, 4.0f);
        g.setColour (theme::lineStrong);
        g.drawRoundedRectangle (r.reduced (0.5f), 4.0f, 1.0f);
        g.setColour (theme::text);
        g.setFont (theme::ui (12.0f));
        g.drawFittedText (text, juce::Rectangle<int> (w, h).reduced (8, 5), juce::Justification::centredLeft, 8);
    }

    juce::Rectangle<int> getTooltipBounds (const juce::String& text, juce::Point<int> pos, juce::Rectangle<int> parent) override
    {
        juce::GlyphArrangement ga;
        ga.addFittedText (theme::ui (12.0f), text, 0, 0, 300.0f, 400.0f, juce::Justification::topLeft, 8);
        const auto bb = ga.getBoundingBox (0, -1, true);
        const int w = (int) std::ceil (juce::jmin (300.0f, bb.getWidth())) + 18;
        const int h = (int) std::ceil (bb.getHeight()) + 12;
        return juce::Rectangle<int> (pos.x > parent.getCentreX() ? pos.x - (w + 12) : pos.x + 16,
                                     pos.y > parent.getCentreY() ? pos.y - (h + 8) : pos.y + 8, w, h)
                   .constrainedWithin (parent);
    }

    void drawAlertBox (juce::Graphics& g, juce::AlertWindow& alert, const juce::Rectangle<int>& textArea, juce::TextLayout& layout) override
    {
        g.fillAll (theme::panel);
        g.setColour (theme::hairline);
        g.drawRect (alert.getLocalBounds(), 1);
        g.setColour (theme::text);
        layout.draw (g, textArea.toFloat());
    }
};
