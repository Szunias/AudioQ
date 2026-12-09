#pragma once

#include "Theme.h"

/**
    Base look for stock JUCE widgets used by VERNIER (popup menus, tooltips, text editors,
    plain buttons). Custom controls draw themselves; this keeps every stock surface on-brand.
    Popup menus, tooltips and text fields in the faceplate colours (the lamp colour marks focus).
    (A PopupMenu window takes its look from the menu, not from its target component: every menu
    is given this one with PopupMenu::setLookAndFeel (&getLookAndFeel()).)
*/
class VernierLookAndFeel : public juce::LookAndFeel_V4
{
public:
    VernierLookAndFeel()
    {
        using namespace Theme;
        setColour (juce::ResizableWindow::backgroundColourId, bg0);
        setColour (juce::PopupMenu::backgroundColourId, bg2);
        setColour (juce::PopupMenu::textColourId, text);
        setColour (juce::PopupMenu::headerTextColourId, textDim);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, bg3);
        setColour (juce::PopupMenu::highlightedTextColourId, text);
        setColour (juce::TooltipWindow::backgroundColourId, bg2);
        setColour (juce::TooltipWindow::textColourId, text);
        setColour (juce::TooltipWindow::outlineColourId, line);
        setColour (juce::TextEditor::backgroundColourId, bg2);
        setColour (juce::TextEditor::textColourId, text);
        setColour (juce::TextEditor::outlineColourId, line);
        setColour (juce::TextEditor::focusedOutlineColourId, lamp);
        setColour (juce::TextButton::buttonColourId, bg2);
        setColour (juce::TextButton::textColourOffId, text);
        setColour (juce::TextButton::textColourOnId, bg0);
        setColour (juce::AlertWindow::backgroundColourId, bg1);
        setColour (juce::AlertWindow::textColourId, text);
        setColour (juce::AlertWindow::outlineColourId, line);
        setColour (juce::Label::textColourId, text);
        setColour (juce::ScrollBar::thumbColourId, bg3);
    }

    juce::Font getPopupMenuFont() override { return Theme::font (13.0f); }

    /** Resize corner: a small triangle of grip dots in the faceplate colours. */
    void drawCornerResizer (juce::Graphics& g, int w, int h, bool isMouseOver, bool isMouseDragging) override
    {
        g.setColour (isMouseOver || isMouseDragging ? Theme::textDim : Theme::textFaint.withAlpha (0.6f));
        const float s = juce::jmin ((float) w, (float) h) / 16.0f;
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col <= row; ++col)
                g.fillEllipse (juce::Rectangle<float> (2.0f * s, 2.0f * s)
                                   .withCentre ({ (float) w - (3.0f + 4.5f * (float) col) * s, (float) h - (3.0f + 4.5f * (float) (row - col)) * s }));
    }
    juce::Font getTextButtonFont (juce::TextButton&, int) override { return Theme::font (12.0f, true); }

    void drawPopupMenuBackground (juce::Graphics& g, int width, int height) override
    {
        g.fillAll (Theme::bg2);
        g.setColour (Theme::line);
        g.drawRect (0, 0, width, height, 1);
    }

    void drawPopupMenuSectionHeader (juce::Graphics& g, const juce::Rectangle<int>& area, const juce::String& sectionName) override
    {
        g.setFont (Theme::label());   // the panels' CAPS label style
        g.setColour (findColour (juce::PopupMenu::headerTextColourId));
        g.drawText (sectionName, area.withTrimmedLeft (14).withTrimmedRight (8).withTrimmedTop (3), juce::Justification::centredLeft, true);
    }

    void drawPopupMenuItem (juce::Graphics& g, const juce::Rectangle<int>& area, bool isSeparator, bool isActive,
                            bool isHighlighted, bool isTicked, bool hasSubMenu, const juce::String& text,
                            const juce::String& shortcutKeyText, const juce::Drawable* icon, const juce::Colour* textColour) override
    {
        if (icon != nullptr || shortcutKeyText.isNotEmpty())   // (not used by VERNIER's menus)
        {
            LookAndFeel_V4::drawPopupMenuItem (g, area, isSeparator, isActive, isHighlighted, isTicked, hasSubMenu, text,
                                               shortcutKeyText, icon, textColour);
            return;
        }
        const auto r = area.toFloat().reduced (4.0f, 1.0f);
        if (isSeparator)
        {
            g.setColour (Theme::line);
            g.fillRect (r.withSizeKeepingCentre (r.getWidth() - 12.0f, 1.0f));
            return;
        }
        const bool hot = isHighlighted && isActive;
        if (hot)
        {
            g.setColour (findColour (juce::PopupMenu::highlightedBackgroundColourId));
            g.fillRoundedRectangle (r, 5.0f);
        }
        const auto ink = hot ? findColour (juce::PopupMenu::highlightedTextColourId)
                             : (textColour != nullptr ? *textColour : findColour (juce::PopupMenu::textColourId)).withMultipliedAlpha (isActive ? 1.0f : 0.5f);
        g.setColour (ink);
        if (isTicked)   // the current choice: a small lit dot (the LED of the pills and chips), not a tick glyph
            g.fillEllipse (juce::Rectangle<float> (5.0f, 5.0f).withCentre ({ r.getX() + 10.0f, r.getCentreY() }));
        g.setFont (getPopupMenuFont());
        g.drawText (text, r.withTrimmedLeft (21.0f).withTrimmedRight (hasSubMenu ? 20.0f : 8.0f), juce::Justification::centredLeft, true);
        if (hasSubMenu)   // the chevron of the menu keys, pointing at the submenu
        {
            const juce::Point<float> c (r.getRight() - 10.0f, r.getCentreY());
            juce::Path chevron;
            chevron.startNewSubPath (c.x - 1.5f, c.y - 3.0f);
            chevron.lineTo (c.x + 1.5f, c.y);
            chevron.lineTo (c.x - 1.5f, c.y + 3.0f);
            g.strokePath (chevron, juce::PathStrokeType (1.3f));
        }
    }

    /** One layout sizes the tooltip box and draws its text. (drawFittedText inside a box sized by a balanced
        TextLayout put some tips on one squashed line in a two-line box.) */
    static juce::TextLayout tooltipLayout (const juce::String& tipText)
    {
        juce::AttributedString s;
        s.append (tipText, Theme::font (12.5f), Theme::text);
        juce::TextLayout tl;
        tl.createLayoutWithBalancedLineLengths (s, 260.0f);
        return tl;
    }

    void drawTooltip (juce::Graphics& g, const juce::String& textToShow, int width, int height) override
    {
        const auto r = juce::Rectangle<float> (0, 0, (float) width, (float) height);
        g.setColour (Theme::bg2);
        g.fillRoundedRectangle (r, 6.0f);
        g.setColour (Theme::line);
        g.drawRoundedRectangle (r.reduced (0.5f), 6.0f, 1.0f);
        tooltipLayout (textToShow).draw (g, r.reduced (11.0f, 7.0f));
    }

    juce::Rectangle<int> getTooltipBounds (const juce::String& tipText, juce::Point<int> screenPos, juce::Rectangle<int> parentArea) override
    {
        const auto tl = tooltipLayout (tipText);
        const int w = (int) std::ceil (tl.getWidth()) + 22, h = (int) std::ceil (tl.getHeight()) + 14;
        return juce::Rectangle<int> (screenPos.x > parentArea.getCentreX() ? screenPos.x - (w + 12) : screenPos.x + 24,
                                     screenPos.y > parentArea.getCentreY() ? screenPos.y - (h + 6) : screenPos.y + 6, w, h)
            .constrainedWithin (parentArea);
    }
};
