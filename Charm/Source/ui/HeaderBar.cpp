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
            g.fillRoundedRectangle (r, 7.0f);
        }

        auto ink = ! enabled ? Theme::textFaint.withAlpha (0.45f) : (over ? Theme::text : Theme::textDim);
        if (glyph == Glyph::power)
        {
            const bool bypassed = getToggleState();
            ink = bypassed ? (over ? Theme::textDim : Theme::textFaint) : accent;
            if (! bypassed)
                Theme::glow (g, path, accent, 1.0f, over ? 0.6f : 0.35f);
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
    juce::Colour accent { 0xffffb547 };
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
        g.fillRoundedRectangle (r, 7.0f);
        g.setColour (Theme::line.brighter (over ? 0.45f : 0.12f));
        g.drawRoundedRectangle (r, 7.0f, 1.0f);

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
    juce::Colour accent { 0xffffb547 };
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
        if (age > 0.5) { rollStart = -1.0; spin = 0.0f; repaint(); return; }
        const float p = (float) (age / 0.5);
        spin = (1.0f - p) * (1.0f - p) * 1.6f * kPi;
        const int f = 1 + (int) ((nowSeconds * 14.0)) % 6;
        if (f != face || p > 0.95f) face = p > 0.95f ? finalFace : f;
        repaint();
    }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (0.5f);
        const float rad = r.getHeight() * 0.5f;
        g.setColour (down ? Theme::bg3 : (over ? Theme::bg3.withAlpha (0.8f) : Theme::bg2));
        g.fillRoundedRectangle (r, rad);
        g.setColour (over ? accent.withAlpha (0.55f) : Theme::line.brighter (0.15f));
        g.drawRoundedRectangle (r, rad, 1.0f);

        // die
        const juce::Point<float> dc { r.getX() + 19.0f, r.getCentreY() };
        const auto rot = juce::AffineTransform::rotation (spin, dc.x, dc.y);
        die.clear();
        die.addRoundedRectangle (juce::Rectangle<float> (13.0f, 13.0f).withCentre (dc), 3.2f);
        die.applyTransform (rot);
        g.setColour (accent);
        g.strokePath (die, juce::PathStrokeType (1.4f));

        juce::Point<int> pips[6];
        const int n = diePips (face, pips);
        pipPath.clear();
        for (int i = 0; i < n; ++i)
            pipPath.addEllipse (juce::Rectangle<float> (2.4f, 2.4f).withCentre ({ dc.x + 3.4f * (float) pips[i].x, dc.y + 3.4f * (float) pips[i].y }));
        pipPath.applyTransform (rot);
        g.fillPath (pipPath);

        g.setFont (caps (10.5f, 0.16f));
        g.setColour (over ? Theme::text : Theme::text.withAlpha (0.9f));
        g.drawText ("SURPRISE", r.withTrimmedLeft (33.0f).withTrimmedRight (10.0f), juce::Justification::centredLeft, false);
    }

private:
    using juce::Button::clicked;
    void clicked (const juce::ModifierKeys& mods) override
    {
        finalFace = 1 + juce::Random::getSystemRandom().nextInt (6);
        rollStart = juce::Time::getMillisecondCounterHiRes() * 0.001;
        if (onSurprise) onSurprise (mods.isShiftDown() || mods.isPopupMenu());
    }

    juce::Colour accent { 0xffffb547 };
    juce::Path die, pipPath;
    double rollStart = -1.0;
    float spin = 0.0f;
    int face = 5, finalFace = 5;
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

    prevButton->onClick = [this] { proc.getPresets().previous(); updatePresetDisplay(); };
    nextButton->onClick = [this] { proc.getPresets().next(); updatePresetDisplay(); };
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
    setAccent (Theme::accent (0));
    refresh();
    updatePresetDisplay();
}

HeaderBar::~HeaderBar()
{
    bypassAttachment.reset();
    dialog.reset();
}

void HeaderBar::buildWordmark()
{
    juce::GlyphArrangement ga;
    ga.addLineOfText (Theme::font (20.0f, true).withExtraKerningFactor (0.24f), "CHARM", 0.0f, 0.0f);
    wordmark.clear();
    ga.createPath (wordmark);
    const auto b = wordmark.getBounds();
    wordmark.applyTransform (juce::AffineTransform::translation (20.0f - b.getX(), 24.0f - b.getCentreY()));
    wordmarkBounds = wordmark.getBounds();

    // four-point spark, tucked at the top right of the wordmark
    sparkCentre = { wordmarkBounds.getRight() + 8.0f, wordmarkBounds.getY() - 0.5f };
    spark.clear();
    for (int i = 0; i < 8; ++i)
    {
        const float a = (float) i * kPi * 0.25f;
        const float rr = (i % 2 == 0) ? 4.6f : 1.15f;
        const juce::Point<float> pt { sparkCentre.x + rr * std::sin (a), sparkCentre.y - rr * std::cos (a) };
        if (i == 0) spark.startNewSubPath (pt); else spark.lineTo (pt);
    }
    spark.closeSubPath();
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

    // wordmark: warm off-white, very slightly deeper at the base
    g.setGradientFill (juce::ColourGradient::vertical (Theme::text, wordmarkBounds.getY(),
                                                       Theme::text.interpolatedWith (Theme::textDim, 0.35f), wordmarkBounds.getBottom()));
    g.fillPath (wordmark);

    // spark (dims while bypassed)
    const auto sparkColour = bypassedShown ? Theme::textFaint : accent;
    g.setGradientFill (juce::ColourGradient (sparkColour.withAlpha (bypassedShown ? 0.0f : 0.35f), sparkCentre.x, sparkCentre.y,
                                             sparkColour.withAlpha (0.0f), sparkCentre.x + 9.0f, sparkCentre.y, true));
    g.fillEllipse (juce::Rectangle<float> (18.0f, 18.0f).withCentre (sparkCentre));
    g.setColour (sparkColour);
    g.fillPath (spark);

    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawSingleLineText ("by Szunio", juce::roundToInt (sparkCentre.x + 9.0f), juce::roundToInt (wordmarkBounds.getBottom()));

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
    repaint (wordmarkBounds.getUnion (juce::Rectangle<float> (18.0f, 18.0f).withCentre (sparkCentre)).getSmallestIntegerContainer().expanded (2));
}

//======================================================================================================
void HeaderBar::refresh()
{
    auto& um = proc.getUndoManager();
    const bool canUndo = um.canUndo(), canRedo = um.canRedo();
    if (canUndo != undoButton->isEnabled()) undoButton->setEnabled (canUndo);
    if (canRedo != redoButton->isEnabled()) redoButton->setEnabled (canRedo);

    const bool bypassed = bypassButton->getToggleState();
    if (bypassed != bypassedShown)
    {
        bypassedShown = bypassed;
        repaint (juce::Rectangle<float> (18.0f, 18.0f).withCentre (sparkCentre).getSmallestIntegerContainer().expanded (2));
    }

    surpriseButton->tick (juce::Time::getMillisecondCounterHiRes() * 0.001);

    if (++slowCounter >= 6)   // ~10 Hz is plenty for names and tooltips
    {
        slowCounter = 0;
        const auto ut = canUndo ? "Undo " + um.getUndoDescription() : juce::String ("Nothing to undo");
        const auto rt = canRedo ? "Redo " + um.getRedoDescription() : juce::String ("Nothing to redo");
        if (ut != undoTip) { undoTip = ut; undoButton->setTooltip (ut.trim()); }
        if (rt != redoTip) { redoTip = rt; redoButton->setTooltip (rt.trim()); }
        updatePresetDisplay();
    }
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

    juce::Component::SafePointer<HeaderBar> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (presetButton.get())
                                                  .withMinimumWidth (presetButton->getWidth()),
                        [safe] (int result)
                        {
                            if (safe == nullptr || result == 0) return;
                            auto& presets = safe->proc.getPresets();
                            if (result == kSavePreset)       safe->showSaveDialog();
                            else if (result == kOpenFolder)
                            {
                                auto folder = PresetManager::getUserPresetFolder();
                                if (folder.createDirectory()) folder.startAsProcess();
                            }
                            else if (result >= 1 && result <= presets.getNumPresets())
                            {
                                presets.load (result - 1);
                                safe->updatePresetDisplay();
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

    juce::Component::SafePointer<HeaderBar> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (menuButton.get()),
                        [safe] (int result)
                        {
                            if (safe == nullptr || result == 0) return;
                            if (result == kAbout) safe->showAbout();
                            else if (result > kScaleBase && safe->onScaleChosen)
                                safe->onScaleChosen ((float) (result - kScaleBase) / 100.0f);
                        });
}

//======================================================================================================
void HeaderBar::openDialog (std::unique_ptr<juce::AlertWindow> aw, std::function<void (int)> onResult)
{
    dialog = std::move (aw);
    dialog->setLookAndFeel (&getLookAndFeel());
    dialog->setColour (juce::AlertWindow::backgroundColourId, Theme::bg1);

    // Shown inside the editor (scaled with the UI) rather than as a separate desktop window.
    if (auto* parent = getParentComponent())
    {
        parent->addAndMakeVisible (*dialog);
        dialog->setCentrePosition (parent->getLocalBounds().getCentre());
    }
    else
    {
        dialog->addToDesktop (juce::ComponentPeer::windowHasDropShadow);
        dialog->setVisible (true);
    }

    juce::Component::SafePointer<HeaderBar> safe (this);
    dialog->enterModalState (true, juce::ModalCallbackFunction::create ([safe, cb = std::move (onResult)] (int result)
    {
        if (safe == nullptr) return;
        if (cb) cb (result);
        // delete the window after the modal machinery is done with it
        juce::MessageManager::callAsync ([safe] { if (safe != nullptr && safe->dialog != nullptr && ! safe->dialog->isCurrentlyModal()) safe->dialog.reset(); });
    }), false);
}

void HeaderBar::showSaveDialog()
{
    auto& pm = proc.getPresets();
    const auto& current = pm.getPreset (pm.getCurrentIndex());
    const auto detached = pm.getDetached();
    const auto suggestion = detached.on ? (detached.name.isNotEmpty() ? detached.name : juce::String ("My sound"))
                                        : (current.factory ? current.name + " (mine)" : current.name);

    auto aw = std::make_unique<juce::AlertWindow> ("Save preset", "Name your sound. It will show up under User.",
                                                   juce::MessageBoxIconType::NoIcon, nullptr);
    aw->addTextEditor ("name", suggestion, {});
    aw->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    auto* raw = aw.get();

    // only the user preset FILE this instance actually has selected may be overwritten without asking (names
    // inside files can repeat, so compare files)
    const juce::File loadedFile = (detached.on || current.factory) ? juce::File() : current.file;
    openDialog (std::move (aw), [this, raw, loadedFile] (int result)
    {
        if (result != 1) return;
        const auto name = raw->getTextEditorContents ("name").trim();
        if (name.isEmpty()) return;
        juce::Component::SafePointer<HeaderBar> safe (this);
        const auto target = PresetManager::userPresetFileFor (name);
        if (target.existsAsFile() && target != loadedFile)
        {
            // never overwrite another user preset silently (asked after this dialog has closed)
            juce::MessageManager::callAsync ([safe, name]
            {
                if (safe != nullptr) safe->confirmOverwrite (name);
            });
            return;
        }
        savePreset (name);
    });

    if (auto* ed = raw->getTextEditor ("name"))
    {
        ed->grabKeyboardFocus();
        ed->selectAll();
    }
}

void HeaderBar::savePreset (const juce::String& name)
{
    if (proc.getPresets().saveUser (name))
        updatePresetDisplay();
    else
    {
        juce::Component::SafePointer<HeaderBar> safe (this);   // (no init-capture: MSVC rejects it in nested lambdas)
        juce::MessageManager::callAsync ([safe]
        {
            if (safe != nullptr)
                safe->showMessage ("Could not save", "CHARM could not write the preset file. Check that the preset folder is writable.");
        });
    }
}

void HeaderBar::confirmOverwrite (const juce::String& name)
{
    auto aw = std::make_unique<juce::AlertWindow> ("Replace preset?",
                                                   "A user preset called \"" + name + "\" already exists. Replace it with the current sound?",
                                                   juce::MessageBoxIconType::NoIcon, nullptr);
    aw->addButton ("Replace", 1, juce::KeyPress (juce::KeyPress::returnKey));
    aw->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    openDialog (std::move (aw), [this, name] (int result)
    {
        if (result == 1) savePreset (name);
    });
}

void HeaderBar::showMessage (const juce::String& title, const juce::String& text)
{
    auto aw = std::make_unique<juce::AlertWindow> (title, text, juce::MessageBoxIconType::NoIcon, nullptr);
    aw->addButton ("OK", 0, juce::KeyPress (juce::KeyPress::returnKey), juce::KeyPress (juce::KeyPress::escapeKey));
    openDialog (std::move (aw), nullptr);
}

void HeaderBar::showAbout()
{
    showMessage ("CHARM",
                 "Version " CHARM_VERSION_STRING "\n\n"
                 "One knob. It listens first.\n"
                 "Drive, tape echo, space, motion and width, mixed for you and loudness-matched.\n\n"
                 "by Szunio");
}
