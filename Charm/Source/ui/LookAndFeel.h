#pragma once

#include "Theme.h"

/**
    Base look for stock JUCE widgets used by CHARM (popup menus, tooltips, text editors,
    plain buttons). Custom controls draw themselves; this keeps every stock surface on-brand.
    The accent colour is stored in the ColourIds below so widgets can follow the flavour.
*/
class CharmLookAndFeel : public juce::LookAndFeel_V4
{
public:
    CharmLookAndFeel()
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
        setColour (juce::TextEditor::focusedOutlineColourId, accent (0));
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
    juce::Font getTextButtonFont (juce::TextButton&, int) override { return Theme::font (12.0f, true); }

    void drawPopupMenuBackground (juce::Graphics& g, int width, int height) override
    {
        g.fillAll (Theme::bg2);
        g.setColour (Theme::line);
        g.drawRect (0, 0, width, height, 1);
    }

    void drawTooltip (juce::Graphics& g, const juce::String& textToShow, int width, int height) override
    {
        const auto r = juce::Rectangle<float> (0, 0, (float) width, (float) height);
        g.setColour (Theme::bg2);
        g.fillRoundedRectangle (r, 6.0f);
        g.setColour (Theme::line);
        g.drawRoundedRectangle (r.reduced (0.5f), 6.0f, 1.0f);
        g.setColour (Theme::text);
        g.setFont (Theme::font (12.5f));
        g.drawFittedText (textToShow, juce::Rectangle<int> (width, height).reduced (10, 6), juce::Justification::centredLeft, 6);
    }

    juce::Rectangle<int> getTooltipBounds (const juce::String& tipText, juce::Point<int> screenPos, juce::Rectangle<int> parentArea) override
    {
        juce::AttributedString s;
        s.append (tipText, Theme::font (12.5f));
        juce::TextLayout tl;
        tl.createLayoutWithBalancedLineLengths (s, 260.0f);
        const int w = (int) tl.getWidth() + 22, h = (int) tl.getHeight() + 14;
        return juce::Rectangle<int> (screenPos.x > parentArea.getCentreX() ? screenPos.x - (w + 12) : screenPos.x + 24,
                                     screenPos.y > parentArea.getCentreY() ? screenPos.y - (h + 6) : screenPos.y + 6, w, h)
            .constrainedWithin (parentArea);
    }
};
