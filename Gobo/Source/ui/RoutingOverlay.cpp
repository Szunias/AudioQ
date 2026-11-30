#include "RoutingOverlay.h"

namespace
{
    juce::String utf8 (const char* s) { return juce::String (juce::CharPointer_UTF8 (s)); }

    struct DawNote { const char* daw; const char* note; };

    // One line per host: where the sidechain lives.
    const DawNote kDawNotes[] = {
        { "Reaper",         "Send the source to channels 3/4 of the GOBO track." },
        { "Ableton Live",   "Pick the source in GOBO's Sidechain dropdown." },
        { "FL Studio",      "Route the source to the mixer insert's sidechain." },
        { "Bitwig",         "Choose the source in the device's sidechain selector." },
        { "Cubase / Nuendo", "Activate side-chain on GOBO, then send the source to it." },
        { "Logic Pro",      "Use the AU Side Chain menu (macOS build)." },
        { "Standalone",     "Audio inputs 3/4 are the reference; 1/2 are the mic." },
    };

    constexpr int kCardW     = 500;
    constexpr int kPadX      = 22;
    constexpr int kBadge     = 18;
    constexpr int kNoteRowH  = 15;
    constexpr int kDawColW   = 104;

    juce::Font bodyFont (bool emphasis = false) { return theme::ui (12.5f, emphasis); }
}

//==============================================================================
/** "DAW notes" disclosure: chevron + label, a toggle button. */
class RoutingOverlay::NotesToggle final : public juce::Button
{
public:
    NotesToggle() : juce::Button ("DAW notes")
    {
        setClickingTogglesState (true);
        setWantsKeyboardFocus (true);
        setTitle ("DAW notes");
        setDescription ("Show where the sidechain lives in common DAWs");
        setTooltip ("Where the sidechain lives in your DAW");
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat();
        if (over || down)
        {
            g.setColour (theme::text.withAlpha (down ? 0.09f : 0.05f));
            g.fillRoundedRectangle (r, 3.0f);
        }
        if (hasKeyboardFocus (false))
        {
            g.setColour (theme::amber.withAlpha (0.7f));
            g.drawRoundedRectangle (r.reduced (0.5f), 3.0f, 1.0f);
        }

        const auto ink = over ? theme::text : theme::textDim;
        const auto c = juce::Point<float> (r.getX() + 10.0f, r.getCentreY());
        juce::Path chevron;
        if (getToggleState())
        {
            chevron.startNewSubPath (c.x - 3.5f, c.y - 1.8f);
            chevron.lineTo (c.x, c.y + 1.8f);
            chevron.lineTo (c.x + 3.5f, c.y - 1.8f);
        }
        else
        {
            chevron.startNewSubPath (c.x - 1.8f, c.y - 3.5f);
            chevron.lineTo (c.x + 1.8f, c.y);
            chevron.lineTo (c.x - 1.8f, c.y + 3.5f);
        }
        g.setColour (ink);
        g.strokePath (chevron, juce::PathStrokeType (1.3f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        g.setFont (theme::ui (11.5f, true));
        g.drawText ("DAW notes", r.withTrimmedLeft (20.0f), juce::Justification::centredLeft, false);
    }
};

//==============================================================================
RoutingOverlay::RoutingOverlay()
{
    auto addRun = [] (juce::AttributedString& s, const juce::String& text, bool emphasis)
    {
        s.append (text, bodyFont (emphasis), theme::text);
    };

    addRun (steps[0].text, "Put GOBO on the ", false);
    addRun (steps[0].text, "mic track", true);
    addRun (steps[0].text, ".", false);

    addRun (steps[1].text, "Send the bleed source (beat, click, other mic) to GOBO's ", false);
    addRun (steps[1].text, "sidechain", true);
    addRun (steps[1].text, utf8 (" \xe2\x80\x94 unprocessed, exactly as played."), false);   // —
    steps[1].highlight = true;

    addRun (steps[2].text, "Press ", false);
    addRun (steps[2].text, "LEARN", true);
    addRun (steps[2].text, " during a part where only the bleed plays.", false);

    for (auto& s : steps)
    {
        s.text.setWordWrap (juce::AttributedString::byWord);
        s.text.setJustification (juce::Justification::topLeft);
        s.text.setLineSpacing (2.0f);
    }

    notesToggle = std::make_unique<NotesToggle>();
    notesToggle->onClick = [this]
    {
        notesOpen = notesToggle->getToggleState();
        layoutCard();
        repaint();
    };
    addAndMakeVisible (*notesToggle);

    juce::String description;
    for (size_t i = 0; i < steps.size(); ++i)
        description << juce::String ((int) i + 1) << ". " << steps[i].text.getText() << "\n";
    setTitle ("Connect the bleed source");
    setDescription (description.trimEnd());
}

RoutingOverlay::~RoutingOverlay() = default;

//==============================================================================
void RoutingOverlay::resized()
{
    layoutCard();
}

void RoutingOverlay::layoutCard()
{
    if (getWidth() < 240 || getHeight() < 120)
    {
        // too small for the card: just the scrim, and nothing takes the mouse
        card = {};
        notesToggle->setBounds ({});
        return;
    }

    // Everything is laid out relative to the card's top-left, then moved into place.
    const int cardW = juce::jmin (kCardW, getWidth() - 32);
    const float innerW = (float) (cardW - 2 * kPadX);
    const float textX = (float) kPadX + kBadge + 12.0f;

    float y = 18.0f;
    titleArea  = { (float) kPadX, y, innerW, 22.0f };
    statusArea = titleArea;
    y += 22.0f + 14.0f;

    for (auto& s : steps)
    {
        s.layout.createLayout (s.text, innerW - (textX - (float) kPadX));
        const float h = s.layout.getHeight();
        // the first text line is centred on the badge
        const float firstLine = s.layout.getNumLines() > 0 ? s.layout.getLine (0).getLineBoundsY().getLength() : h;
        s.badge = { (float) kPadX, y, (float) kBadge, (float) kBadge };
        s.body  = { textX, y + ((float) kBadge - firstLine) * 0.5f, innerW - (textX - (float) kPadX), h };
        y = juce::jmax (s.badge.getBottom(), s.body.getBottom()) + 9.0f;
    }

    y += 4.0f;
    dividerY = y;
    y += 8.0f;
    const auto toggleY = y;
    y += 22.0f;

    if (notesOpen)
    {
        y += 6.0f;
        notesArea = { (float) kPadX, y, innerW, (float) (kNoteRowH * (int) std::size (kDawNotes)) };
        y = notesArea.getBottom();
    }
    else
    {
        notesArea = {};
    }
    y += 14.0f;

    card = juce::Rectangle<int> (cardW, juce::roundToInt (y)).withCentre (getLocalBounds().getCentre());

    const auto origin = card.getPosition().toFloat();
    titleArea  += origin;
    statusArea += origin;
    notesArea  += origin;
    dividerY   += origin.y;
    for (auto& s : steps)
    {
        s.badge += origin;
        s.body  += origin;
    }
    notesToggle->setBounds (card.getX() + kPadX - 6, card.getY() + juce::roundToInt (toggleY), 98, 22);
}

bool RoutingOverlay::hitTest (int x, int y)
{
    // Only the card is solid; clicks around it reach the views underneath.
    return card.contains (x, y);
}

//==============================================================================
void RoutingOverlay::paint (juce::Graphics& g)
{
    // Soft scrim over the PATH and SPECTRUM panels
    g.setColour (theme::bg.withAlpha (0.72f));
    g.fillRoundedRectangle (getLocalBounds().toFloat(), 6.0f);

    if (! g.getClipBounds().intersects (card.expanded (12)))
        return;

    // Card with a soft, cheap shadow (three translucent layers, no blur)
    const auto cardF = card.toFloat();
    for (int i = 3; i >= 1; --i)
    {
        const float spread = 3.0f * (float) i;
        g.setColour (juce::Colours::black.withAlpha (0.10f));
        g.fillRoundedRectangle (cardF.expanded (spread).translated (0.0f, 2.0f + (float) i), 8.0f + spread);
    }
    g.setColour (theme::raised);
    g.fillRoundedRectangle (cardF, 8.0f);
    g.setColour (theme::lineStrong);
    g.drawRoundedRectangle (cardF.reduced (0.5f), 8.0f, 1.0f);

    // Title + status
    g.setColour (theme::text);
    g.setFont (theme::ui (15.0f, true));
    g.drawText ("Connect the bleed source", titleArea, juce::Justification::centredLeft, false);

    const auto statusFont = theme::ui (11.0f);
    const juce::String status ("Sidechain not connected");
    const float statusW = juce::GlyphArrangement::getStringWidth (statusFont, status);
    const auto led = juce::Rectangle<float> (6.0f, 6.0f).withCentre ({ statusArea.getRight() - statusW - 9.0f, statusArea.getCentreY() });
    g.setColour (theme::warn);
    g.drawEllipse (led.reduced (0.5f), 1.0f);
    g.setColour (theme::textDim);
    g.setFont (statusFont);
    g.drawText (status, statusArea, juce::Justification::centredRight, false);

    // Steps
    for (size_t i = 0; i < steps.size(); ++i)
    {
        const auto& s = steps[i];
        g.setColour (s.highlight ? theme::amber : theme::lineStrong);
        g.drawEllipse (s.badge.reduced (0.5f), 1.0f);
        g.setColour (s.highlight ? theme::amber : theme::textDim);
        g.setFont (theme::mono (11.0f));
        g.drawText (juce::String ((int) i + 1), s.badge, juce::Justification::centred, false);
        s.layout.draw (g, s.body);
    }

    g.setColour (theme::hairline);
    g.fillRect (juce::Rectangle<float> (titleArea.getX(), dividerY, titleArea.getWidth(), 1.0f));

    // DAW notes
    if (notesOpen)
    {
        auto row = notesArea.withHeight ((float) kNoteRowH);
        for (const auto& n : kDawNotes)
        {
            g.setColour (theme::text);
            g.setFont (theme::ui (11.0f, true));
            g.drawText (n.daw, row.withWidth ((float) kDawColW), juce::Justification::centredLeft, true);
            g.setColour (theme::textDim);
            g.setFont (theme::ui (11.0f));
            g.drawText (utf8 (n.note), row.withTrimmedLeft ((float) kDawColW), juce::Justification::centredLeft, true);
            row.translate (0.0f, (float) kNoteRowH);
        }
    }
}

std::unique_ptr<juce::AccessibilityHandler> RoutingOverlay::createAccessibilityHandler()
{
    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::group);
}
