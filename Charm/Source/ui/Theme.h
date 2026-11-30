#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

/**
    CHARM visual language: a hardware faceplate.

    A fixed, evenly lit graphite panel with off-white legends. Light only comes from things that are lit
    on a real unit: LEDs, segment meters and the value ring of a knob. There are no glows, auras or
    decorative gradients, and the panel never changes colour. One lamp colour (amber, shared with GOBO)
    marks every active state; each flavour has its own LED colour, shown only on that flavour's key.

    Every size below is in design units of the 880 x 560 canvas (the editor scales the whole canvas with
    an AffineTransform).
*/
namespace Theme
{
    using juce::Colour;

    // faceplate (neutral graphite, a touch warm)
    inline const Colour bg0      { 0xff111110 };   // window, recesses, LED wells
    inline const Colour bg1      { 0xff181817 };   // panels
    inline const Colour bg2      { 0xff201f1e };   // keys, raised controls
    inline const Colour bg3      { 0xff2a2927 };   // key tops, tracks, hover
    inline const Colour line     { 0xff2f2e2b };   // hairlines
    inline const Colour text     { 0xffece8e1 };   // legends
    inline const Colour textDim  { 0xff9d9a93 };
    inline const Colour textFaint{ 0xff67655f };

    // lamps
    inline const Colour lamp     { 0xffe9a93b };   // the one indicator colour (shared with GOBO)
    inline const Colour good     { 0xff7ccf8f };   // "done" / healthy states
    inline const Colour warn     { 0xffe2574c };   // nothing heard, clipping
    inline const Colour hot      { 0xffe2574c };

    /** Each flavour's LED colour (0 Tape Echo, 1 Dream, 2 Crystal, 3 Grit, 4 Wide, 5 Dub): muted, like real LEDs
        behind a lens. Used for that flavour's key LED only; everything else uses the lamp colour. */
    inline Colour flavourLed (int flavour)
    {
        static const Colour c[] = { Colour (0xffd9a04a), Colour (0xffa391d6), Colour (0xff86b9cf),
                                    Colour (0xffd46a45), Colour (0xff63b99e), Colour (0xffb5c24e) };
        return c[juce::jlimit (0, 5, flavour)];
    }

    /** Short label for flavour keys. */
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
    inline juce::Font caps (float size, float kerning = 0.08f) { return font (size, true).withExtraKerningFactor (kerning); }
    inline juce::Font label()   { return caps (10.5f, 0.1f); }   // section and control legends
    inline juce::Font value()   { return font (12.5f); }
    inline juce::Font body()    { return font (12.0f); }
    inline juce::Font title()   { return font (15.0f, true); }

    // geometry
    inline constexpr float radius = 8.0f;      // panel corner radius
    inline constexpr float keyRadius = 5.0f;   // keys and small controls
    inline constexpr float pad = 14.0f;

    /** Panel background: flat fill, a faint top highlight (clipped to the 40 units it covers) and a hairline. */
    inline void panel (juce::Graphics& g, juce::Rectangle<float> r, float cornerRadius = radius)
    {
        g.setColour (bg1);
        g.fillRoundedRectangle (r, cornerRadius);
        {
            juce::Graphics::ScopedSaveState save (g);
            g.reduceClipRegion (r.withHeight (40.0f).getSmallestIntegerContainer());
            g.setGradientFill (juce::ColourGradient::vertical (juce::Colours::white.withAlpha (0.03f), r.getY(),
                                                               juce::Colours::transparentWhite, r.getY() + 40.0f));
            g.fillRoundedRectangle (r, cornerRadius);
        }
        g.setColour (line);
        g.drawRoundedRectangle (r.reduced (0.5f), cornerRadius, 1.0f);
    }

    /** A panel LED. Off: a dark lens with a faint tint of its colour inside a bezel. Lit: the colour with a small
        specular highlight and a lens halo of at most 2 units. `lit` (0..1) fades between the two. */
    inline void led (juce::Graphics& g, juce::Point<float> centre, float diameter, Colour colour, float lit)
    {
        lit = juce::jlimit (0.0f, 1.0f, lit);
        const auto lens = juce::Rectangle<float> (diameter, diameter).withCentre (centre);
        if (lit > 0.01f)
        {
            g.setColour (colour.withAlpha (0.16f * lit));
            g.fillEllipse (lens.expanded (2.0f));
        }
        g.setColour (juce::Colours::black.withAlpha (0.45f));
        g.drawEllipse (lens.expanded (0.5f), 1.0f);
        g.setColour (bg0.interpolatedWith (colour, 0.14f + 0.86f * lit));
        g.fillEllipse (lens);
        if (lit < 0.99f)
        {
            g.setColour (colour.withAlpha (0.28f * (1.0f - lit)));
            g.drawEllipse (lens.reduced (0.5f), 1.0f);
        }
        g.setColour (juce::Colours::white.withAlpha (0.05f + 0.32f * lit));
        g.fillEllipse (lens.reduced (diameter * 0.31f).translated (-diameter * 0.1f, -diameter * 0.1f));
    }

    /** A hardware key body: a slightly raised top with a 1-unit highlight on its upper edge and a hairline border.
        `down` sinks it by a unit; `latched` (a selected mode key) sits in, darker and without the highlight.
        Returns the face area actually drawn (moved down while pressed), for the legend. */
    inline juce::Rectangle<float> key (juce::Graphics& g, juce::Rectangle<float> r, bool over, bool down,
                                       bool latched = false, float corner = keyRadius, bool enabled = true)
    {
        r = r.reduced (0.5f);
        if (down && enabled) r.translate (0.0f, 1.0f);
        const bool in = latched || (down && enabled);
        g.setGradientFill (juce::ColourGradient::vertical (in ? bg2 : bg3.brighter (0.07f), r.getY(),
                                                           in ? bg2.darker (0.12f) : bg2.darker (0.05f), r.getBottom()));
        g.fillRoundedRectangle (r, corner);
        if (! in)
        {
            g.setColour (juce::Colours::white.withAlpha (enabled ? 0.07f : 0.03f));
            g.fillRect (r.reduced (corner, 0.0f).withHeight (1.0f).translated (0.0f, 1.0f));
        }
        g.setColour (line.brighter (over && enabled ? 0.55f : (in ? 0.1f : 0.2f)));
        g.drawRoundedRectangle (r, corner, 1.0f);
        return r;
    }

    /** A row of LED segments: `lit` of `count` segments in `on` (the last one partly lit for a fractional
        count), the rest dark. `hotFrom` (segment index) and later segments light in `hotColour`. */
    inline void segmentRow (juce::Graphics& g, juce::Rectangle<float> r, int count, float lit, Colour on,
                            float gap = 2.0f, int hotFrom = -1, Colour hotColour = warn)
    {
        const float segW = (r.getWidth() - gap * (float) (count - 1)) / (float) count;
        for (int i = 0; i < count; ++i)
        {
            const auto seg = juce::Rectangle<float> (r.getX() + (float) i * (segW + gap), r.getY(), segW, r.getHeight());
            const float amount = juce::jlimit (0.0f, 1.0f, lit - (float) i);
            const auto c = (hotFrom >= 0 && i >= hotFrom) ? hotColour : on;
            g.setColour (bg0.withAlpha (0.85f).interpolatedWith (c, amount));
            g.fillRect (seg);
        }
    }
}
