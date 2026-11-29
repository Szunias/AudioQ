#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

/** GOBO design tokens. Every colour and font in the UI comes from here. */
namespace theme
{
    // Surfaces
    inline const juce::Colour bg        { 0xFF121417 };   // window
    inline const juce::Colour panel     { 0xFF181B20 };   // panels
    inline const juce::Colour raised    { 0xFF1F232A };   // controls, cards
    inline const juce::Colour hairline  { 0xFF2A2F37 };   // borders, separators
    inline const juce::Colour grid      { 0xFF22262D };   // plot grids
    inline const juce::Colour plotBg    { 0xFF0F1114 };   // plot interiors

    // Text
    inline const juce::Colour text      { 0xFFD5D9E0 };
    inline const juce::Colour textDim   { 0xFF8A919C };
    inline const juce::Colour textFaint { 0xFF5C626C };

    // Semantics: amber = bleed / model / reference, cyan = clean output
    inline const juce::Colour amber     { 0xFFE9A93B };
    inline const juce::Colour cyan      { 0xFF4FC3D9 };
    inline const juce::Colour micLine   { 0xFF9AA3AE };
    inline const juce::Colour warn      { 0xFFE2574C };   // GUARD and NO REFERENCE only
    inline const juce::Colour focusDim  { juce::Colour (0x73000000) };   // black @ 45 %

    // Aliases used by the LookAndFeel
    inline const juce::Colour accent      { amber };
    inline const juce::Colour line        { hairline };
    inline const juce::Colour lineStrong  { 0xFF3A404A };
    inline const juce::Colour panelRaised { raised };
    inline const juce::Colour bgDeep      { plotBg };

    // Typography (system faces; tabular numerals via the monospaced face)
    inline juce::Font ui (float size, bool semibold = false)
    {
        return juce::Font (juce::FontOptions (size, semibold ? juce::Font::bold : juce::Font::plain));
    }

    inline juce::Font mono (float size, bool bold = false)
    {
        return juce::Font (juce::FontOptions (juce::Font::getDefaultMonospacedFontName(), size,
                                              bold ? juce::Font::bold : juce::Font::plain));
    }

    inline juce::Font font (float size, bool bold = false) { return ui (size, bold); }

    /** Uppercase section label with letter spacing (10.5 px, semibold, dim). */
    inline void drawSectionLabel (juce::Graphics& g, const juce::String& textToDraw, juce::Rectangle<int> area,
                                  juce::Justification just = juce::Justification::centredLeft)
    {
        g.setColour (textDim);
        g.setFont (ui (10.5f, true).withExtraKerningFactor (0.08f));
        g.drawText (textToDraw.toUpperCase(), area, just, false);
    }

    /** Standard panel: fill + 1 px hairline border, 6 px corners. */
    inline void drawPanel (juce::Graphics& g, juce::Rectangle<float> r, juce::Colour fill = panel)
    {
        g.setColour (fill);
        g.fillRoundedRectangle (r, 6.0f);
        g.setColour (hairline);
        g.drawRoundedRectangle (r.reduced (0.5f), 6.0f, 1.0f);
    }
}
