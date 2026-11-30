#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

/**
    CHARM visual language.

    Warm near-black surfaces, one vivid accent per flavour (the whole UI takes on the
    colour of the selected flavour and cross-fades when it changes), soft glows instead
    of hard borders, generous spacing. Every size below is in design units of the
    880 x 560 canvas (the editor scales the whole canvas with an AffineTransform).
*/
namespace Theme
{
    using juce::Colour;

    // surfaces
    inline const Colour bg0      { 0xff0d0b10 };   // window
    inline const Colour bg1      { 0xff16131a };   // panels
    inline const Colour bg2      { 0xff1f1b24 };   // raised controls
    inline const Colour bg3      { 0xff2a2530 };   // hover / tracks
    inline const Colour line     { 0xff2f2a36 };   // hairlines
    inline const Colour text     { 0xfff3eee8 };
    inline const Colour textDim  { 0xffa79fb0 };
    inline const Colour textFaint{ 0xff6d6577 };
    inline const Colour good     { 0xff5fe3a1 };
    inline const Colour warn     { 0xffffc24a };
    inline const Colour hot      { 0xffff5e5e };

    /** Flavour accents: 0 Tape Echo, 1 Dream, 2 Crystal, 3 Grit, 4 Wide, 5 Dub. */
    inline Colour accent (int flavour)
    {
        static const Colour c[] = { Colour (0xffffb547), Colour (0xffb48cff), Colour (0xff7fdbff),
                                    Colour (0xffff6a3d), Colour (0xff3de0b0), Colour (0xffd4ff3a) };
        return c[juce::jlimit (0, 5, flavour)];
    }

    /** A second, cooler/warmer partner colour for gradients on each flavour. */
    inline Colour accent2 (int flavour)
    {
        static const Colour c[] = { Colour (0xffff6f61), Colour (0xff6fb6ff), Colour (0xffc7a6ff),
                                    Colour (0xffffd24a), Colour (0xff5aa9ff), Colour (0xff3de0b0) };
        return c[juce::jlimit (0, 5, flavour)];
    }

    /** Short glyph-free label for flavour chips. */
    inline const char* flavourShort (int flavour)
    {
        static const char* n[] = { "TAPE ECHO", "DREAM", "CRYSTAL", "GRIT", "WIDE", "DUB" };
        return n[juce::jlimit (0, 5, flavour)];
    }

    // typography (design units)
    inline juce::Font font (float size, bool bold = false)
    {
        return juce::Font (juce::FontOptions (size, bold ? juce::Font::bold : juce::Font::plain));
    }
    inline juce::Font label()   { return font (10.5f, true).withExtraKerningFactor (0.12f); }  // CAPS labels
    inline juce::Font value()   { return font (12.5f); }
    inline juce::Font body()    { return font (12.0f); }
    inline juce::Font title()   { return font (15.0f, true); }

    // geometry
    inline constexpr float radius = 10.0f;     // panel corner radius
    inline constexpr float pad = 14.0f;

    /** Soft outer glow: draws `p` stroked several times with decreasing alpha. */
    inline void glow (juce::Graphics& g, const juce::Path& p, Colour c, float width, float intensity = 1.0f)
    {
        for (int i = 4; i >= 1; --i)
        {
            g.setColour (c.withAlpha (0.06f * intensity * (float) (5 - i)));
            g.strokePath (p, juce::PathStrokeType (width + (float) i * width * 0.9f,
                                                   juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
    }

    /** Panel background: flat fill + faint top highlight + hairline. */
    inline void panel (juce::Graphics& g, juce::Rectangle<float> r, float cornerRadius = radius)
    {
        g.setColour (bg1);
        g.fillRoundedRectangle (r, cornerRadius);
        juce::ColourGradient hi (juce::Colours::white.withAlpha (0.035f), r.getX(), r.getY(),
                                 juce::Colours::transparentWhite, r.getX(), r.getY() + 40.0f, false);
        g.setGradientFill (hi);
        g.fillRoundedRectangle (r, cornerRadius);
        g.setColour (line);
        g.drawRoundedRectangle (r.reduced (0.5f), cornerRadius, 1.0f);
    }
}
