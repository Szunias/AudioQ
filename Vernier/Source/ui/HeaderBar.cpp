#include "HeaderBar.h"
#include "../Presets.h"
#include <map>

#ifndef VERNIER_VERSION_STRING
 #define VERNIER_VERSION_STRING "1.0.0"
#endif

namespace
{
    /** VERNIER as monoline geometric letters (siblings of the CHARM and GOBO wordmarks). */
    juce::Path makeWordmark (float H, float w, float& advanceOut)
    {
        using MC = juce::MathConstants<float>;
        const float half = w * 0.5f, gap = H * 0.17f;
        juce::Path lines;
        float x = 0.0f;

        auto V = [&]
        {
            const float W = H * 0.80f;
            lines.startNewSubPath (x + half * 0.6f, 0.0f);
            lines.lineTo (x + W * 0.5f, H - w * 1.1f);
            lines.lineTo (x + W - half * 0.6f, 0.0f);
            x += W + gap * 0.6f;
        };
        auto E = [&]
        {
            const float W = H * 0.58f;
            lines.startNewSubPath (x + W, half);
            lines.lineTo (x + half, half);
            lines.lineTo (x + half, H - half);
            lines.lineTo (x + W, H - half);
            lines.startNewSubPath (x + half, H * 0.5f);
            lines.lineTo (x + W * 0.9f, H * 0.5f);
            x += W + gap;
        };
        auto R = [&]
        {
            const float W = H * 0.64f, yM = H * 0.54f, rt = (yM - half) * 0.5f, bx = x + W - half - rt;
            lines.startNewSubPath (x + half, H);
            lines.lineTo (x + half, half);
            lines.lineTo (bx, half);
            lines.addCentredArc (bx, half + rt, rt, rt, 0.0f, 0.0f, MC::pi, false);
            lines.lineTo (x + half, yM);
            lines.startNewSubPath (x + W * 0.42f, yM);
            lines.lineTo (x + W - half, H);
            x += W + gap;
        };
        auto N = [&]
        {
            const float W = H * 0.72f;
            lines.startNewSubPath (x + half, H);
            lines.lineTo (x + half, 0.0f);
            lines.startNewSubPath (x + W - half, H);
            lines.lineTo (x + W - half, 0.0f);
            lines.startNewSubPath (x + half, w * 0.5f);
            lines.lineTo (x + W - half, H - w * 0.5f);
            x += W + gap;
        };
        auto I = [&]
        {
            lines.startNewSubPath (x + half, 0.0f);
            lines.lineTo (x + half, H);
            x += w + gap;
        };
        V(); E(); R(); N(); I(); E(); R();
        juce::Path filled;
        juce::PathStrokeType (w, juce::PathStrokeType::mitered, juce::PathStrokeType::butt).createStrokedPath (filled, lines);
        advanceOut = x - gap;
        return filled;
    }
}

//==============================================================================
class HeaderBar::IconKey : public juce::Button
{
public:
    enum class Glyph { prev, next, undo, redo, dots };
    IconKey (Glyph g, const juce::String& title, const juce::String& tip) : juce::Button (title), glyph (g)
    {
        setTitle (title);
        setTooltip (tip);
        setMouseCursor (juce::MouseCursor::PointingHandCursor);
    }
    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto r = getLocalBounds().toFloat().reduced (1.0f);
        const bool enabled = isEnabled();
        if (enabled && (over || down))
        {
            g.setColour (down ? Theme::bg3 : Theme::bg2);
            g.fillRoundedRectangle (r, Theme::keyRadius);
        }
        const auto c = r.getCentre();
        juce::Path p;
        switch (glyph)
        {
            case Glyph::prev: p.startNewSubPath (c.x + 2, c.y - 5); p.lineTo (c.x - 3, c.y); p.lineTo (c.x + 2, c.y + 5); break;
            case Glyph::next: p.startNewSubPath (c.x - 2, c.y - 5); p.lineTo (c.x + 3, c.y); p.lineTo (c.x - 2, c.y + 5); break;
            case Glyph::undo: case Glyph::redo:
            {
                juce::Path a;
                a.startNewSubPath (9.0f, 14.0f); a.lineTo (4.0f, 9.0f); a.lineTo (9.0f, 4.0f);
                a.startNewSubPath (20.0f, 20.0f); a.lineTo (20.0f, 13.0f);
                a.cubicTo (20.0f, 10.8f, 18.2f, 9.0f, 16.0f, 9.0f); a.lineTo (4.0f, 9.0f);
                auto t = juce::AffineTransform::translation (-12.0f, -12.0f).scaled (0.62f);
                if (glyph == Glyph::redo) t = t.scaled (-1.0f, 1.0f);
                a.applyTransform (t.translated (c.x, c.y + 0.5f));
                p = a;
                break;
            }
            case Glyph::dots:
                for (int i = -1; i <= 1; ++i) p.addEllipse (juce::Rectangle<float> (3.0f, 3.0f).withCentre ({ c.x + 5.5f * (float) i, c.y }));
                break;
        }
        g.setColour (! enabled ? Theme::textFaint.withAlpha (0.45f) : (over ? Theme::text : Theme::textDim));
        if (glyph == Glyph::dots) g.fillPath (p);
        else g.strokePath (p, juce::PathStrokeType (1.6f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
    }
private:
    Glyph glyph;
};

//==============================================================================
HeaderBar::HeaderBar (BandModel& m) : model (m), proc (m.processor())
{
    using G = IconKey::Glyph;
    prevKey = std::make_unique<IconKey> (G::prev, "Previous preset", "Previous preset");
    nextKey = std::make_unique<IconKey> (G::next, "Next preset", "Next preset");
    undoKey = std::make_unique<IconKey> (G::undo, "Undo", "Undo");
    redoKey = std::make_unique<IconKey> (G::redo, "Redo", "Redo");
    menuKey = std::make_unique<IconKey> (G::dots, "Menu", "Save preset, preset folder, UI size, about");

    for (juce::Component* c : std::initializer_list<juce::Component*> { prevKey.get(), nextKey.get(), undoKey.get(), redoKey.get(),
                                                                        menuKey.get(), &presetKey, &aKey, &bKey, &copyKey, &modeKey, &bypassKey })
        addAndMakeVisible (c);
    addChildComponent (saveField);
    addChildComponent (saveOk);
    addChildComponent (saveCancel);
    saveField.setFont (Theme::font (13.0f));
    saveField.setTextToShowWhenEmpty ("Preset name", Theme::textFaint);
    saveField.onReturnKey = [this] { finishSave (true); };
    saveField.onEscapeKey = [this] { finishSave (false); };
    saveOk.onClick = [this] { finishSave (true); };
    saveCancel.onClick = [this] { finishSave (false); };

    modeKey.setParameter (model.global (vparams::ids::mode), vparams::modeNames());
    modeKey.setTooltip ("Processing: Zero Latency (analog-matched, no delay), Natural Phase (analog phase, a little delay) "
                        "or Linear Phase (no phase shift; higher resolution costs more latency).");
    bypassKey.setParameter (model.global (vparams::ids::bypass));
    bypassKey.setTooltip ("Bypass (latency-matched: the dry signal keeps the same delay)");
    aKey.setTooltip ("Compare: A");
    bKey.setTooltip ("Compare: B");
    copyKey.setTooltip ("Copy the current sound to the other slot");
    presetKey.setTooltip ("Presets");

    prevKey->onClick = [this] { proc.getPresets().previous(); refresh(); };
    nextKey->onClick = [this] { proc.getPresets().next(); refresh(); };
    undoKey->onClick = [this] { proc.undo(); refresh(); };
    redoKey->onClick = [this] { proc.redo(); refresh(); };
    menuKey->onClick = [this] { showMainMenu(); };
    presetKey.onMenu = [this] { showPresetMenu(); };
    aKey.onClick = [this] { proc.selectAB (0); refresh(); };
    bKey.onClick = [this] { proc.selectAB (1); refresh(); };
    copyKey.onClick = [this] { proc.copyCurrentToOtherAB(); refresh(); };

    float advance = 0.0f;
    wordmark = makeWordmark (15.0f, 2.5f, advance);
    wordmark.applyTransform (juce::AffineTransform::translation (20.0f, 24.0f - 7.5f));
    wordmarkBounds = wordmark.getBounds();
    refresh();
}

HeaderBar::~HeaderBar() = default;

void HeaderBar::resized()
{
    const int y = 10, h = 28;
    prevKey->setBounds (236, y, 24, h);
    presetKey.setBounds (262, y, 270, h);
    nextKey->setBounds (534, y, 24, h);
    saveField.setBounds (262, y, 170, h);
    saveOk.setBounds (436, y, 46, h);
    saveCancel.setBounds (486, y, 72, h);
    aKey.setBounds (572, y, 28, h);
    bKey.setBounds (602, y, 28, h);
    copyKey.setBounds (632, y, 48, h);
    undoKey->setBounds (690, y, 28, h);
    redoKey->setBounds (720, y, 28, h);
    modeKey.setBounds (760, 6, 220, 36);
    bypassKey.setBounds (990, y, 76, h);
    menuKey->setBounds (1068, y, 26, h);
}

void HeaderBar::paint (juce::Graphics& g)
{
    const auto b = getLocalBounds().toFloat();
    g.setColour (Theme::bg1);
    g.fillRect (b);
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (0.0f, b.getBottom() - 1.0f, b.getWidth(), 1.0f));
    g.setColour (Theme::text);
    g.fillPath (wordmark);
    g.setFont (Theme::font (10.5f));
    g.setColour (Theme::textFaint);
    g.drawSingleLineText ("by Szunio", juce::roundToInt (wordmarkBounds.getRight() + 9.0f), juce::roundToInt (wordmarkBounds.getBottom()));
}

void HeaderBar::refresh()
{
    auto& um = proc.getUndoManager();
    undoKey->setEnabled (um.canUndo());
    redoKey->setEnabled (um.canRedo());
    undoKey->setTooltip (um.canUndo() ? "Undo " + um.getUndoDescription() : juce::String ("Undo"));
    redoKey->setTooltip (um.canRedo() ? "Redo " + um.getRedoDescription() : juce::String ("Redo"));
    aKey.setLit (proc.getABSlot() == 0);
    bKey.setLit (proc.getABSlot() == 1);

    if (++counter % 6 == 0 || counter == 1)
    {
        auto& presets = proc.getPresets();
        presetKey.setText (presets.getCurrentName() + (presets.isModified() ? " *" : ""));
    }
    const int lat = proc.getEngineLatency();
    const double ms = 1000.0 * lat / std::max (1.0, proc.getSampleRateForUi());
    const auto mode = (int) proc.getEngineMode();
    modeKey.setText (vparams::modeNames()[mode] + (lat > 0 ? "  " + juce::String (ms, ms < 10.0 ? 1 : 0) + " ms" : juce::String()));
}

void HeaderBar::showPresetMenu()
{
    auto& presets = proc.getPresets();
    presets.rescan();
    juce::PopupMenu m;
    std::map<juce::String, juce::PopupMenu> byCategory;
    juce::StringArray order;
    const auto& list = presets.getList();
    for (int i = 0; i < (int) list.size(); ++i)
    {
        const auto& e = list[(size_t) i];
        if (! order.contains (e.category)) order.add (e.category);
        byCategory[e.category].addItem (i + 1, e.name, true, i == presets.getCurrentIndex());
    }
    for (const auto& cat : order) m.addSubMenu (cat, byCategory[cat]);
    m.addSeparator();
    m.addItem (10001, "Save preset...");
    m.addItem (10002, "Open preset folder");
    m.setLookAndFeel (&getLookAndFeel());
    juce::Component::SafePointer<HeaderBar> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&presetKey), [safe] (int r)
    {
        if (safe == nullptr || r == 0) return;
        if (r == 10001) { safe->startSave(); return; }
        if (r == 10002) { auto f = PresetManager::userFolder(); f.createDirectory(); f.startAsProcess(); return; }
        safe->proc.getPresets().load (r - 1);
        safe->refresh();
    });
}

void HeaderBar::startSave()
{
    presetKey.setVisible (false);
    nextKey->setVisible (false);
    saveField.setText (proc.getPresets().getCurrentName(), false);
    saveField.setVisible (true);
    saveOk.setVisible (true);
    saveCancel.setVisible (true);
    saveField.grabKeyboardFocus();
    saveField.selectAll();
}

void HeaderBar::finishSave (bool save)
{
    if (save && saveField.getText().trim().isNotEmpty())
        proc.getPresets().saveUser (saveField.getText());
    saveField.setVisible (false);
    saveOk.setVisible (false);
    saveCancel.setVisible (false);
    presetKey.setVisible (true);
    nextKey->setVisible (true);
    refresh();
}

void HeaderBar::showMainMenu()
{
    juce::PopupMenu m, sizes;
    for (int pct : { 75, 90, 100, 125, 150, 175, 200 })
        sizes.addItem (30000 + pct, juce::String (pct) + " %");
    m.addItem (1, "Save preset...");
    m.addItem (2, "Open preset folder");
    m.addSubMenu ("Interface size", sizes);
    m.addSeparator();
    m.addItem (3, "About VERNIER");
    m.setLookAndFeel (&getLookAndFeel());
    juce::Component::SafePointer<HeaderBar> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (menuKey.get()), [safe] (int r)
    {
        if (safe == nullptr || r == 0) return;
        if (r == 1) safe->startSave();
        else if (r == 2) { auto f = PresetManager::userFolder(); f.createDirectory(); f.startAsProcess(); }
        else if (r == 3)
            juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::NoIcon, "VERNIER " VERNIER_VERSION_STRING,
                "Precision equaliser by Szunio.\n24 bands, zero latency / natural / linear phase, dynamic EQ, mid/side, "
                "EQ match, collisions.\nLegends set in Inter (SIL Open Font License 1.1).");
        else if (r >= 30000 && safe->onScaleChosen) safe->onScaleChosen ((float) (r - 30000) / 100.0f);
    });
}
