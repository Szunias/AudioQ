#include "HeaderBar.h"
#include "Theme.h"

#ifndef CHARM_VERSION_STRING
 #define CHARM_VERSION_STRING "1.0.0"
#endif

namespace
{
    constexpr float kPi = juce::MathConstants<float>::pi;

    enum MenuIds : int
    {
        kSavePreset = 10001,
        kOpenFolder = 10002,
        kAbout      = 20001,
        kScaleBase  = 30000   // + percent
    };

    bool colourMoved (juce::Colour a, juce::Colour b) noexcept
    {
        return std::abs ((int) a.getRed()   - (int) b.getRed())
             + std::abs ((int) a.getGreen() - (int) b.getGreen())
             + std::abs ((int) a.getBlue()  - (int) b.getBlue())
             + std::abs ((int) a.getAlpha() - (int) b.getAlpha()) > 2;
    }

    juce::Font caps (float size, float kerning = 0.12f) { return Theme::font (size, true).withExtraKerningFactor (kerning); }

    /** Parameters that belong to the session, not to the sound (PresetManager never loads or saves them). */
    bool isSessionParam (const juce::String& id)
    {
        return id == "BYPASS" || id == "SYNC" || id == "BPM" || id == "OUTPUT" || id == "THROW";
    }

    /** Positions of the pips of a die face on a 3 x 3 grid (-1, 0, 1). */
    int diePips (int face, juce::Point<int>* out) noexcept
    {
        switch (juce::jlimit (1, 6, face))
        {
            case 1:  out[0] = { 0, 0 }; return 1;
            case 2:  out[0] = { -1, -1 }; out[1] = { 1, 1 }; return 2;
            case 3:  out[0] = { -1, -1 }; out[1] = { 0, 0 }; out[2] = { 1, 1 }; return 3;
            case 4:  out[0] = { -1, -1 }; out[1] = { 1, -1 }; out[2] = { -1, 1 }; out[3] = { 1, 1 }; return 4;
            case 6:  out[0] = { -1, -1 }; out[1] = { 1, -1 }; out[2] = { -1, 1 }; out[3] = { 1, 1 };
                     out[4] = { -1, 0 }; out[5] = { 1, 0 }; return 6;
            default: out[0] = { -1, -1 }; out[1] = { 1, -1 }; out[2] = { -1, 1 }; out[3] = { 1, 1 };
                     out[4] = { 0, 0 }; return 5;
        }
    }
}

namespace
{
    /** The CHARM wordmark as monoline geometric letters (a sibling of GOBO's): cap height H, stroke w, origin at the
        top left of the cap height. Round letters overshoot a little, straight ones end flat on the cap lines. */
    juce::Path makeWordmark (float H, float w, float& advanceOut)
    {
        using MC = juce::MathConstants<float>;
        const float half = w * 0.5f, over = H * 0.015f;
        const float gapRound = H * 0.13f, gapStraight = H * 0.17f;
        juce::Path lines;
        float x = 0.0f;

        // C: a circle open towards 3 o'clock
        {
            const float D = H + 2.0f * over, r = (D - w) * 0.5f, g = MC::pi * 0.23f;
            lines.addCentredArc (x + D * 0.5f, H * 0.5f, r, r, 0.0f, MC::halfPi + g, MC::halfPi + MC::twoPi - g, true);
            x += D - gapRound * 0.3f;   // the open side already carries its own space
        }
        // H
        {
            const float W = H * 0.70f;
            lines.startNewSubPath (x + half, 0.0f);      lines.lineTo (x + half, H);
            lines.startNewSubPath (x + W - half, 0.0f);  lines.lineTo (x + W - half, H);
            lines.startNewSubPath (x + half, H * 0.5f);  lines.lineTo (x + W - half, H * 0.5f);
            x += W + gapStraight;
        }
        // A: an arch with a crossbar
        {
            const float W = H * 0.74f, r = (W - w) * 0.5f, top = half + r;
            lines.startNewSubPath (x + half, H);
            lines.lineTo (x + half, top);
            lines.addCentredArc (x + W * 0.5f, top, r, r, 0.0f, -MC::halfPi, MC::halfPi, false);
            lines.lineTo (x + W - half, H);
            lines.startNewSubPath (x + half, H * 0.6f);  lines.lineTo (x + W - half, H * 0.6f);
            x += W + gapStraight;
        }
        // R: stem, a bowl down to just below the middle, and a straight leg
        {
            const float W = H * 0.64f, yM = H * 0.54f, rt = (yM - half) * 0.5f, bx = x + W - half - rt;
            lines.startNewSubPath (x + half, H);
            lines.lineTo (x + half, half);
            lines.lineTo (bx, half);
            lines.addCentredArc (bx, half + rt, rt, rt, 0.0f, 0.0f, MC::pi, false);
            lines.lineTo (x + half, yM);
            lines.startNewSubPath (x + W * 0.42f, yM);   lines.lineTo (x + W - half, H);
            x += W + gapStraight;
        }
        // M: two stems and a V
        {
            const float W = H * 0.90f, yV = H * 0.66f;
            lines.startNewSubPath (x + half, H);         lines.lineTo (x + half, 0.0f);
            lines.startNewSubPath (x + W - half, H);     lines.lineTo (x + W - half, 0.0f);
            lines.startNewSubPath (x + half, w * 0.55f);
            lines.lineTo (x + W * 0.5f, yV);
            lines.lineTo (x + W - half, w * 0.55f);
            x += W;
        }

        juce::Path filled;
        juce::PathStrokeType (w, juce::PathStrokeType::mitered, juce::PathStrokeType::butt).createStrokedPath (filled, lines);
        advanceOut = x;
        return filled;
    }
}

//======================================================================================================
/** Small square icon button (chevrons, undo / redo, power, menu dots). */
class HeaderBar::IconButton : public juce::Button
{
public:
    enum class Glyph { prev, next, undo, redo, power, dots };

    IconButton (Glyph g, const juce::String& accessibleTitle, const juce::String& tip)
        : juce::Button (accessibleTitle), glyph (g)
    {
        setTitle (accessibleTitle);
        setTooltip (tip);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }

    void setAccent (juce::Colour c) { accent = c; if (glyph == Glyph::power) repaint(); }

    void resized() override { buildGlyph(); }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (1.0f);
        const bool enabled = isEnabled();
        if (enabled && (over || down))
        {
            g.setColour (down ? Theme::bg3 : Theme::bg2);
            g.fillRoundedRectangle (r, Theme::keyRadius);
        }

        auto ink = ! enabled ? Theme::textFaint.withAlpha (0.45f) : (over ? Theme::text : Theme::textDim);
        if (glyph == Glyph::power)
        {
            const bool bypassed = getToggleState();
            ink = bypassed ? (over ? Theme::textDim : Theme::textFaint) : accent;
        }

        g.setColour (ink);
        if (glyph == Glyph::dots) g.fillPath (path);
        else g.strokePath (path, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }

private:
    void buildGlyph()
    {
        path.clear();
        const auto c = getLocalBounds().toFloat().getCentre();
        switch (glyph)
        {
            case Glyph::prev:
                path.startNewSubPath (c.x + 2.0f, c.y - 5.0f);
                path.lineTo (c.x - 3.0f, c.y);
                path.lineTo (c.x + 2.0f, c.y + 5.0f);
                break;
            case Glyph::next:
                path.startNewSubPath (c.x - 2.0f, c.y - 5.0f);
                path.lineTo (c.x + 3.0f, c.y);
                path.lineTo (c.x - 2.0f, c.y + 5.0f);
                break;
            case Glyph::undo:
            case Glyph::redo:
            {
                // arrow pointing back, its tail curling down (drawn on a 24-unit grid, then fitted)
                juce::Path p;
                p.startNewSubPath (9.0f, 14.0f);
                p.lineTo (4.0f, 9.0f);
                p.lineTo (9.0f, 4.0f);
                p.startNewSubPath (20.0f, 20.0f);
                p.lineTo (20.0f, 13.0f);
                p.cubicTo (20.0f, 10.8f, 18.2f, 9.0f, 16.0f, 9.0f);
                p.lineTo (4.0f, 9.0f);
                auto t = juce::AffineTransform::translation (-12.0f, -12.0f).scaled (0.62f);
                if (glyph == Glyph::redo) t = t.scaled (-1.0f, 1.0f);
                path = p;
                path.applyTransform (t.translated (c.x, c.y + 0.5f));
                break;
            }
            case Glyph::power:
                path.addCentredArc (c.x, c.y + 0.8f, 6.0f, 6.0f, 0.0f, 0.22f * kPi, 1.78f * kPi, true);
                path.startNewSubPath (c.x, c.y - 6.5f);
                path.lineTo (c.x, c.y - 0.5f);
                break;
            case Glyph::dots:
                for (int i = -1; i <= 1; ++i)
                    path.addEllipse (juce::Rectangle<float> (3.2f, 3.2f).withCentre ({ c.x + 5.5f * (float) i, c.y }));
                break;
        }
    }

    const Glyph glyph;
    juce::Colour accent { 0xffe9a93b };
    juce::Path path;
};

//======================================================================================================
/** The preset name box: category, name (+ "*" when modified) and a dropdown chevron. */
class HeaderBar::PresetButton : public juce::Button
{
public:
    PresetButton() : juce::Button ("Preset")
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTooltip ("Presets: click to browse by category, save your own sound or open the preset folder.");
    }

    void setAccent (juce::Colour c) { accent = c; if (modified) repaint(); }

    void setPreset (const juce::String& categoryName, const juce::String& presetName, bool isModified)
    {
        const auto cat = categoryName.toUpperCase();
        if (cat == category && presetName == name && isModified == modified) return;
        category = cat;
        name = presetName;
        modified = isModified;
        setTitle ("Preset: " + name + (modified ? " (modified)" : ""));
        repaint();
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (Theme::bg0.withAlpha (down ? 0.75f : 0.5f));
        g.fillRoundedRectangle (r, Theme::keyRadius);
        g.setColour (Theme::line.brighter (over ? 0.45f : 0.12f));
        g.drawRoundedRectangle (r, Theme::keyRadius, 1.0f);

        // category (left)
        const auto catFont = caps (8.5f, 0.14f);
        const float catW = category.isEmpty() ? 0.0f : juce::GlyphArrangement::getStringWidth (catFont, category) + 2.0f;
        g.setFont (catFont);
        g.setColour (Theme::textFaint);
        g.drawText (category, juce::Rectangle<float> (r.getX() + 11.0f, r.getY(), catW, r.getHeight()), juce::Justification::centredLeft, false);

        // chevron (right)
        const juce::Point<float> cv { r.getRight() - 14.0f, r.getCentreY() + 0.5f };
        chevron.clear();
        chevron.startNewSubPath (cv.x - 3.5f, cv.y - 2.0f);
        chevron.lineTo (cv.x, cv.y + 1.8f);
        chevron.lineTo (cv.x + 3.5f, cv.y - 2.0f);
        g.setColour (over ? Theme::text : Theme::textDim);
        g.strokePath (chevron, juce::PathStrokeType (1.5f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        // name, centred in the box while it fits between category and chevron
        const auto nameFont = Theme::font (13.0f);
        const float side = juce::jmax (catW + 18.0f, 26.0f);
        const auto nameArea = r.reduced (side, 0.0f);
        const float starW = modified ? 9.0f : 0.0f;
        const float nameW = juce::jmin (nameArea.getWidth() - starW, juce::GlyphArrangement::getStringWidth (nameFont, name) + 1.0f);
        const float x = nameArea.getCentreX() - (nameW + starW) * 0.5f;
        g.setFont (nameFont);
        g.setColour (Theme::text);
        g.drawText (name, juce::Rectangle<float> (x, r.getY(), nameW, r.getHeight()), juce::Justification::centredLeft, true);
        if (modified)
        {
            g.setColour (accent);
            g.drawText ("*", juce::Rectangle<float> (x + nameW + 2.0f, r.getY() - 1.0f, starW, r.getHeight()), juce::Justification::centredLeft, false);
        }
    }

private:
    juce::String category, name;
    bool modified = false;
    juce::Colour accent { 0xffe9a93b };
    juce::Path chevron;
};

//======================================================================================================
/** SURPRISE with a die that rolls for a moment when clicked. */
class HeaderBar::SurpriseButton : public juce::Button
{
public:
    std::function<void (bool changeFlavour)> onSurprise;

    SurpriseButton() : juce::Button ("Surprise")
    {
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
        setTitle ("Surprise me");
        setTooltip ("Surprise me: a fresh variation of this sound. Shift-click (or right-click) to jump to a "
                    "different flavour as well. Undo brings the last one back.");
    }

    void setAccent (juce::Colour c) { accent = c; repaint(); }

    void tick (double nowSeconds)
    {
        if (rollStart < 0.0) return;
        const double age = nowSeconds - rollStart;
        const int f = age > 0.3 ? finalFace : 1 + (int) (nowSeconds * 14.0) % 6;   // a short roll, then the new face
        if (age > 0.3) rollStart = -1.0;
        if (f != face) { face = f; repaint(); }
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = Theme::key (g, getLocalBounds().toFloat(), over, down);

        // die
        const juce::Point<float> dc { r.getX() + 18.0f, r.getCentreY() };
        const auto ink = over ? Theme::text : Theme::textDim;
        g.setColour (ink);
        g.drawRoundedRectangle (juce::Rectangle<float> (13.0f, 13.0f).withCentre (dc), 2.5f, 1.3f);
        juce::Point<int> pips[6];
        const int n = diePips (face, pips);
        for (int i = 0; i < n; ++i)
            g.fillEllipse (juce::Rectangle<float> (2.3f, 2.3f).withCentre ({ dc.x + 3.3f * (float) pips[i].x, dc.y + 3.3f * (float) pips[i].y }));

        g.setFont (Theme::caps (10.5f, 0.1f));
        g.setColour (over ? Theme::text : Theme::text.withAlpha (0.9f));
        g.drawText ("SURPRISE", r.withTrimmedLeft (32.0f).withTrimmedRight (8.0f), juce::Justification::centredLeft, false);
    }

private:
    using juce::Button::clicked;
    void clicked (const juce::ModifierKeys& mods) override
    {
        finalFace = 1 + juce::Random::getSystemRandom().nextInt (6);
        rollStart = juce::Time::getMillisecondCounterHiRes() * 0.001;
        if (onSurprise) onSurprise (mods.isShiftDown() || mods.isPopupMenu());
    }

    juce::Colour accent { 0xffe9a93b };
    double rollStart = -1.0;
    int face = 5, finalFace = 5;
};

//======================================================================================================
/** Editor-local dialog: an overlay over the whole editor canvas that dims it and swallows every click on it, with a
    small panel (title, message, optional name field, buttons). Nothing here enters a modal state: JUCE's modal
    manager is shared by every instance loaded from the plugin binary, so an app-modal AlertWindow blocked every
    other CHARM editor in the host (and stayed modal while the host hid this one's window). This blocks only the
    editor it sits in, and it is deleted with that editor. Return = the first (default) button, Escape = result 0. */
class HeaderBar::Dialog : public juce::Component
{
public:
    Dialog (const juce::String& titleText, const juce::String& messageText, const std::vector<DialogButton>& specs,
            bool withTextField, const juce::String& initialText, std::function<void (int)> onFinish)
        : titleString (titleText), messageString (messageText), finishCallback (std::move (onFinish))
    {
        setTitle (titleText);
        setDescription (messageText);
        setWantsKeyboardFocus (true);
        setFocusContainerType (FocusContainerType::keyboardFocusContainer);   // Tab stays inside the dialog
        setInterceptsMouseClicks (true, true);

        if (withTextField)
        {
            field = std::make_unique<juce::TextEditor> ("name");
            field->setTitle ("Name");
            field->setFont (Theme::font (13.0f));
            field->setText (initialText, false);
            field->setSelectAllWhenFocused (true);
            field->onReturnKey = [this] { finish (defaultResult); };
            field->onEscapeKey = [this] { finish (0); };
            addAndMakeVisible (*field);
        }
        for (size_t i = 0; i < specs.size(); ++i)
        {
            auto* b = buttons.add (new juce::TextButton (specs[i].text));
            const int result = specs[i].result;
            b->onClick = [this, result] { finish (result); };
            if (i == 0)
            {
                defaultResult = result;
                b->setColour (juce::TextButton::buttonColourId, Theme::bg3);   // the Return button stands out
            }
            addAndMakeVisible (b);
        }
    }

    juce::String getText() const { return field != nullptr ? field->getText() : juce::String(); }

    /** Puts the keyboard focus where typing belongs (the name field, else the dialog for Return / Escape). */
    void focusFirst()
    {
        if (field != nullptr) { field->grabKeyboardFocus(); field->selectAll(); }
        else grabKeyboardFocus();
    }

    bool keyPressed (const juce::KeyPress& key) override
    {
        if (key == juce::KeyPress::returnKey) { finish (defaultResult); return true; }
        if (key == juce::KeyPress::escapeKey) { finish (0); return true; }
        return false;
    }

    void mouseDown (const juce::MouseEvent&) override {}   // swallowed: the editor beneath is blocked

    void resized() override
    {
        const auto area = getLocalBounds().toFloat();
        const float w = juce::jmin (340.0f, area.getWidth() - 32.0f), pad = 18.0f;
        juce::AttributedString text;
        text.append (messageString, Theme::body(), Theme::textDim);
        messageLayout.createLayout (text, w - 2.0f * pad);
        const float h = pad + 20.0f + 8.0f + messageLayout.getHeight() + (field != nullptr ? 14.0f + 26.0f : 0.0f) + 18.0f + 28.0f + pad;
        panel = juce::Rectangle<float> (w, h).withCentre (area.getCentre());

        float y = panel.getY() + pad + 28.0f + messageLayout.getHeight();
        if (field != nullptr)
        {
            y += 14.0f;
            field->setBounds (juce::Rectangle<float> (panel.getX() + pad, y, w - 2.0f * pad, 26.0f).toNearestInt());
            y += 26.0f;
        }
        y += 18.0f;
        float x = panel.getRight() - pad;
        for (int i = buttons.size(); --i >= 0;)   // right-aligned, in the order given (default first)
        {
            auto* b = buttons[i];
            const float bw = juce::jmax (84.0f, juce::GlyphArrangement::getStringWidth (Theme::font (12.0f, true), b->getButtonText()) + 28.0f);
            x -= bw;
            b->setBounds (juce::Rectangle<float> (x, y, bw, 28.0f).toNearestInt());
            x -= 8.0f;
        }
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colours::black.withAlpha (0.5f));   // the editor beneath is dimmed: it is blocked
        Theme::panel (g, panel);
        g.setColour (Theme::text);
        g.setFont (Theme::title());
        const float pad = 18.0f;
        g.drawText (titleString, juce::Rectangle<float> (panel.getX() + pad, panel.getY() + pad, panel.getWidth() - 2.0f * pad, 20.0f),
                    juce::Justification::centredLeft, true);
        messageLayout.draw (g, juce::Rectangle<float> (panel.getX() + pad, panel.getY() + pad + 28.0f,
                                                       panel.getWidth() - 2.0f * pad, messageLayout.getHeight()));
    }

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override
    {
        return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::dialogWindow);
    }

private:
    void finish (int result)
    {
        if (finished) return;   // (a click and a key in the same moment)
        finished = true;
        if (finishCallback) finishCallback (result);
    }

    const juce::String titleString, messageString;
    std::function<void (int)> finishCallback;
    std::unique_ptr<juce::TextEditor> field;
    juce::OwnedArray<juce::TextButton> buttons;
    juce::TextLayout messageLayout;
    juce::Rectangle<float> panel;
    int defaultResult = 0;
    bool finished = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Dialog)
};

//======================================================================================================
HeaderBar::HeaderBar (CharmAudioProcessor& p) : proc (p)
{
    using G = IconButton::Glyph;
    prevButton   = std::make_unique<IconButton> (G::prev,  "Previous preset", "Previous preset");
    nextButton   = std::make_unique<IconButton> (G::next,  "Next preset", "Next preset");
    undoButton   = std::make_unique<IconButton> (G::undo,  "Undo", "Undo");
    redoButton   = std::make_unique<IconButton> (G::redo,  "Redo", "Redo");
    bypassButton = std::make_unique<IconButton> (G::power, "Bypass",
        "Bypass: hear your track without CHARM. Click again to switch the effect back on.");
    menuButton   = std::make_unique<IconButton> (G::dots,  "Menu", "UI size and About");
    presetButton = std::make_unique<PresetButton>();
    surpriseButton = std::make_unique<SurpriseButton>();

    bypassButton->setClickingTogglesState (true);
    if (auto* bp = proc.getAPVTS().getParameter (ParamIDs::bypass))
        bypassAttachment = std::make_unique<juce::ButtonParameterAttachment> (*bp, *bypassButton, nullptr);   // bypass is not an undo step

    // (rescanned first: stepping must reach presets another instance has saved since)
    prevButton->onClick = [this] { rescanPresets(); proc.getPresets().previous(); updatePresetDisplay(); };
    nextButton->onClick = [this] { rescanPresets(); proc.getPresets().next(); updatePresetDisplay(); };
    undoButton->onClick = [this] { proc.undo(); refresh(); };
    redoButton->onClick = [this] { proc.redo(); refresh(); };
    menuButton->onClick = [this] { showMainMenu(); };
    presetButton->onClick = [this] { showPresetMenu(); };
    surpriseButton->onSurprise = [this] (bool changeFlavour) { proc.surprise (changeFlavour); refresh(); };

    for (juce::Component* c : std::initializer_list<juce::Component*> { prevButton.get(), nextButton.get(), presetButton.get(),
                                                                        surpriseButton.get(), undoButton.get(), redoButton.get(),
                                                                        bypassButton.get(), menuButton.get() })
        addAndMakeVisible (c);

    for (auto* param : proc.getParameters())
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*> (param))
            if (! isSessionParam (ranged->getParameterID()))
                soundParams.push_back (ranged);

    buildWordmark();
    setAccent (Theme::lamp);
    refresh();
    updatePresetDisplay();
}

HeaderBar::~HeaderBar()
{
    // A menu still open (the host closing the editor) must not keep using the editor's look and feel, which is
    // destroyed with the editor: it falls back to the default one until it dismisses itself (its target is gone).
    if (openMenu != nullptr) openMenu->setLookAndFeel (nullptr);
    bypassAttachment.reset();
    dialogResult = nullptr;
    dialog.reset();    // (removes the overlay from the canvas, which outlives the header)
    retired.reset();
}

void HeaderBar::buildWordmark()
{
    constexpr float capH = 15.0f;
    float advance = 0.0f;
    wordmark = makeWordmark (capH, 2.5f, advance);
    wordmark.applyTransform (juce::AffineTransform::translation (20.0f, 24.0f - capH * 0.5f));
    wordmarkBounds = wordmark.getBounds();
}

void HeaderBar::resized()
{
    const int y = 10, h = 28;
    prevButton->setBounds (288, y, 28, h);
    presetButton->setBounds (320, y, 240, h);
    nextButton->setBounds (564, y, 28, h);

    surpriseButton->setBounds (614, y, 110, h);
    undoButton->setBounds (734, y, 28, h);
    redoButton->setBounds (764, y, 28, h);
    bypassButton->setBounds (802, y, 28, h);
    menuButton->setBounds (836, y, 28, h);
}

void HeaderBar::paint (juce::Graphics& g)
{
    const auto b = getLocalBounds().toFloat();
    g.setGradientFill (juce::ColourGradient::vertical (Theme::bg1.withAlpha (0.92f), 0.0f, Theme::bg1.withAlpha (0.55f), b.getBottom()));
    g.fillRect (b);
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (0.0f, b.getBottom() - 1.0f, b.getWidth(), 1.0f));

    // wordmark (flat off-white) and byline on its baseline
    g.setColour (Theme::text);
    g.fillPath (wordmark);
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawSingleLineText ("by Szunio", juce::roundToInt (wordmarkBounds.getRight() + 9.0f), juce::roundToInt (wordmarkBounds.getBottom()));

    // hairline between history and bypass / menu
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (797.0f, 16.0f, 1.0f, 16.0f));
}

void HeaderBar::setAccent (juce::Colour c)
{
    if (! colourMoved (c, accent)) return;
    accent = c;
    bypassButton->setAccent (c);
    presetButton->setAccent (c);
    surpriseButton->setAccent (c);
    repaint();
}

//======================================================================================================
void HeaderBar::refresh()
{
    auto& um = proc.getUndoManager();
    const bool canUndo = um.canUndo(), canRedo = um.canRedo();
    if (canUndo != undoButton->isEnabled()) undoButton->setEnabled (canUndo);
    if (canRedo != redoButton->isEnabled()) redoButton->setEnabled (canRedo);

    surpriseButton->tick (juce::Time::getMillisecondCounterHiRes() * 0.001);

    if (++slowCounter >= 6)   // ~10 Hz is plenty for names and tooltips
    {
        slowCounter = 0;
        const auto ut = canUndo ? "Undo " + um.getUndoDescription() : juce::String ("Nothing to undo");
        const auto rt = canRedo ? "Redo " + um.getRedoDescription() : juce::String ("Nothing to redo");
        if (ut != undoTip) { undoTip = ut; undoButton->setTooltip (ut.trim()); }
        if (rt != redoTip) { redoTip = rt; redoButton->setTooltip (rt.trim()); }

        // A session restored before its user preset existed here (saved since by another instance, or copied
        // into the folder) is attached once the file appears: looked for about once a second while detached.
        if (++attachPoll >= 10)
        {
            attachPoll = 0;
            const auto d = proc.getPresets().getDetached();
            if (! d.on) attachTried = {};
            else if (! d.factory && d.name.isNotEmpty() && d.name != attachTried
                     && PresetManager::userPresetFileFor (d.name).existsAsFile())
            {
                attachTried = d.name;   // (one try per name: the file's own name inside may differ)
                proc.getPresets().rescanUserPresets();
            }
        }
        updatePresetDisplay();
    }
}

void HeaderBar::rescanPresets()
{
    proc.getPresets().rescanUserPresets();
    updatePresetDisplay();
}

juce::Component* HeaderBar::getOpenDialog() const noexcept { return dialog.get(); }

void HeaderBar::showMenu (juce::PopupMenu& menu, juce::Component& target, int minWidth, std::function<void (int)> onResult)
{
    // The menu window takes its look and feel from the menu, not from the target component: without this every
    // menu came up in JUCE's stock blue-grey instead of the CHARM look.
    menu.setLookAndFeel (&getLookAndFeel());
    juce::Component::SafePointer<HeaderBar> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&target).withMinimumWidth (minWidth),
                        [safe, cb = std::move (onResult)] (int result)
                        {
                            if (safe == nullptr) return;
                            safe->openMenu = nullptr;
                            if (result != 0 && cb) cb (result);
                        });
    // the menu window is now the topmost modal component (see ~HeaderBar)
    if (auto* mcm = juce::ModalComponentManager::getInstanceWithoutCreating())
        openMenu = mcm->getModalComponent (0);
}

void HeaderBar::updatePresetDisplay()
{
    auto& pm = proc.getPresets();
    if (pm.getNumPresets() == 0) { presetButton->setPreset ({}, "No presets", false); return; }
    if (pm.isDetached())   // the session's preset is not on this machine (or an old session): no reference to compare
    {
        presetButton->setPreset ({}, pm.getCurrentName(), false);   // no category label: the whole width for the name
        return;
    }
    const auto& preset = pm.getPreset (pm.getCurrentIndex());
    presetButton->setPreset (preset.category, preset.name, soundDiffersFromPreset());
}

bool HeaderBar::soundDiffersFromPreset() const
{
    auto& pm = proc.getPresets();
    if (pm.isDetached()) return false;
    const auto& preset = pm.getPreset (pm.getCurrentIndex());
    for (auto* prm : soundParams)
    {
        float target = prm->getDefaultValue();   // normalised
        for (const auto& entry : preset.values)
            if (entry.first == prm->getParameterID())
            {
                target = prm->convertTo0to1 (entry.second);
                break;
            }
        const auto& range = prm->getNormalisableRange();
        const float span = juce::jmax (1.0e-6f, range.end - range.start);
        const float diff = std::abs (prm->convertFrom0to1 (prm->getValue()) - prm->convertFrom0to1 (target));
        if (diff > 1.0e-3f * span) return true;
    }
    return false;
}

//======================================================================================================
void HeaderBar::showPresetMenu()
{
    rescanPresets();   // other instances may have saved presets since (or files were copied into the folder)
    auto& pm = proc.getPresets();
    const int numFactory = pm.getNumFactoryPresets();
    const int current = pm.isDetached() ? -1 : pm.getCurrentIndex();

    juce::PopupMenu menu;
    juce::StringArray categories;
    for (int i = 0; i < numFactory; ++i)
        categories.addIfNotAlreadyThere (pm.getPreset (i).category);

    for (const auto& cat : categories)
    {
        menu.addSectionHeader (cat.toUpperCase());
        for (int i = 0; i < numFactory; ++i)
            if (pm.getPreset (i).category == cat)
                menu.addItem (i + 1, pm.getPreset (i).name, true, i == current);
    }

    if (pm.getNumPresets() > numFactory)
    {
        menu.addSectionHeader ("USER");
        for (int i = numFactory; i < pm.getNumPresets(); ++i)
            menu.addItem (i + 1, pm.getPreset (i).name, true, i == current);
    }

    menu.addSeparator();
    menu.addItem (kSavePreset, "Save preset...");
    menu.addItem (kOpenFolder, "Open preset folder");

    showMenu (menu, *presetButton, presetButton->getWidth(), [this] (int result)
    {
        auto& presets = proc.getPresets();
        if (result == kSavePreset)       showSaveDialog();
        else if (result == kOpenFolder)
        {
            auto folder = PresetManager::getUserPresetFolder();
            if (folder.createDirectory()) folder.startAsProcess();
        }
        else if (result >= 1 && result <= presets.getNumPresets())
        {
            presets.load (result - 1);
            updatePresetDisplay();
        }
    });
}

void HeaderBar::showMainMenu()
{
    juce::PopupMenu menu;
    menu.addSectionHeader ("UI SIZE");
    const int currentPct = juce::roundToInt (proc.getUiScale() * 100.0f);
    for (int pct : { 75, 100, 125, 150, 200 })
        menu.addItem (kScaleBase + pct, juce::String (pct) + " %", true, std::abs (currentPct - pct) <= 3);
    menu.addSeparator();
    menu.addItem (kAbout, "About CHARM");

    showMenu (menu, *menuButton, 0, [this] (int result)
    {
        if (result == kAbout) showAbout();
        else if (result > kScaleBase && onScaleChosen)
            onScaleChosen ((float) (result - kScaleBase) / 100.0f);
    });
}

//======================================================================================================
void HeaderBar::openDialog (const juce::String& title, const juce::String& message, std::vector<DialogButton> buttons,
                            bool withTextField, const juce::String& initialText,
                            std::function<void (int, const juce::String&)> onResult)
{
    if (dialog != nullptr)   // one at a time: a newer dialog replaces an open one (which then answers nothing)
    {
        dialogResult = nullptr;
        dialog.reset();
    }
    dialogResult = std::move (onResult);
    dialog = std::make_unique<Dialog> (title, message, buttons, withTextField, initialText, [this] (int r) { closeDialog (r); });

    // On the editor's design canvas (scaled with the UI, above everything on it), covering all of it
    if (auto* canvas = getParentComponent())
    {
        canvas->addAndMakeVisible (*dialog);
        dialog->setBounds (canvas->getLocalBounds());
    }
    else
    {
        dialog->setSize (420, 260);
        dialog->addToDesktop (juce::ComponentPeer::windowHasDropShadow);
        dialog->setVisible (true);
    }
    dialog->focusFirst();
}

void HeaderBar::closeDialog (int result)
{
    if (dialog == nullptr) return;
    const auto text = dialog->getText();
    auto callback = std::move (dialogResult);
    dialogResult = nullptr;

    // Called from one of the dialog's own buttons or key handlers: take it off screen now, delete it after that
    // call has returned (deleting a component inside its child's click handler would pull it from under JUCE).
    dialog->setVisible (false);
    if (dialog->isOnDesktop()) dialog->removeFromDesktop();
    else if (auto* parent = dialog->getParentComponent()) parent->removeChildComponent (dialog.get());
    retired = std::move (dialog);
    juce::Component::SafePointer<HeaderBar> safe (this);
    juce::MessageManager::callAsync ([safe] { if (safe != nullptr) safe->retired.reset(); });

    if (callback) callback (result, text);   // may open the next dialog (Replace?, an error)
}

void HeaderBar::showSaveDialog()
{
    auto& pm = proc.getPresets();
    const auto& current = pm.getPreset (pm.getCurrentIndex());
    const auto detached = pm.getDetached();
    const auto suggestion = detached.on ? (detached.name.isNotEmpty() ? detached.name : juce::String ("My sound"))
                                        : (current.factory ? current.name + " (mine)" : current.name);

    // only the user preset FILE this instance actually has selected may be overwritten without asking (names
    // inside files can repeat, so compare files)
    const juce::File loadedFile = (detached.on || current.factory) ? juce::File() : current.file;
    openDialog ("Save preset", "Name your sound. It will show up under User.", { { "Save", 1 }, { "Cancel", 0 } },
                true, suggestion, [this, loadedFile] (int result, const juce::String& text)
    {
        if (result != 1) return;
        const auto name = text.trim();
        if (name.isEmpty()) return;
        const auto target = PresetManager::userPresetFileFor (name);
        if (target.existsAsFile() && target != loadedFile)
        {
            confirmOverwrite (name);   // never overwrite another user preset silently
            return;
        }
        savePreset (name);
    });
}

void HeaderBar::savePreset (const juce::String& name)
{
    if (proc.getPresets().saveUser (name))
        updatePresetDisplay();
    else
        showMessage ("Could not save", "CHARM could not write the preset file. Check that the preset folder is writable.");
}

void HeaderBar::confirmOverwrite (const juce::String& name)
{
    openDialog ("Replace preset?", "A user preset called \"" + name + "\" already exists. Replace it with the current sound?",
                { { "Replace", 1 }, { "Cancel", 0 } }, false, {}, [this, name] (int result, const juce::String&)
    {
        if (result == 1) savePreset (name);
    });
}

void HeaderBar::showMessage (const juce::String& title, const juce::String& text)
{
    openDialog (title, text, { { "OK", 0 } }, false, {}, nullptr);
}

void HeaderBar::showAbout()
{
    showMessage ("CHARM",
                 "Version " CHARM_VERSION_STRING "\n\n"
                 "One knob. It listens first.\n"
                 "Drive, tape echo, space, motion and width, mixed for you and loudness-matched.\n\n"
                 "by Szunio");
}
