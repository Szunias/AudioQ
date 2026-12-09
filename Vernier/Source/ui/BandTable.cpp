#include "BandTable.h"
#include "Theme.h"

namespace ids = vparams::ids;

namespace
{
    constexpr float kRowH = 22.0f, kHeadH = 22.0f;
    const char* const kHeads[] = { "#", "ON", "SHAPE", "FREQ", "GAIN", "Q", "SLOPE", "PLACE", "DYN", "THRESH", "RANGE", "RATIO", "ATT", "REL", "LIVE" };
    const float kWeights[] = { 0.4f, 0.45f, 1.15f, 0.95f, 0.85f, 0.65f, 1.0f, 0.75f, 0.45f, 0.95f, 0.8f, 0.75f, 0.75f, 0.8f, 0.8f };
}

BandTable::BandTable (BandModel& m, EditorState& s) : model (m), state (s)
{
    setTitle ("Band table");
    setDescription ("Every band and every setting. Drag a number or double-click it to type.");
    addChildComponent (editor);
    editor.setFont (Theme::font (12.0f));
    editor.setJustification (juce::Justification::centred);
    editor.onReturnKey = [this] { commit(); };
    editor.onEscapeKey = [this] { editor.setVisible (false); };   // cancels (hidden, the focus loss that follows commits nothing)
    editor.onFocusLost = [this] { commit(); };
    state.addChangeListener (this);
}

BandTable::~BandTable()
{
    state.removeChangeListener (this);
}

void BandTable::resized()
{
    float total = 0.0f;
    for (float w : kWeights) total += w;
    float x = 8.0f;
    const float avail = (float) getWidth() - 16.0f;
    for (int c = 0; c < numCols; ++c)
    {
        colX[(size_t) c] = x;
        colW[(size_t) c] = avail * kWeights[c] / total;
        x += colW[(size_t) c];
    }
    clampScroll();
}

void BandTable::rebuildRows()
{
    rows.clear();
    for (int b = 0; b < vparams::kNumBands; ++b) if (shown[(size_t) b].used) rows.push_back (b);
    std::sort (rows.begin(), rows.end(), [this] (int a, int b) { return shown[(size_t) a].freq < shown[(size_t) b].freq; });
    clampScroll();   // fewer rows (undo, a preset): never scrolled past the last one
}

void BandTable::clampScroll()
{
    const float content = (float) rows.size() * kRowH, view = (float) getHeight() - kHeadH;
    scroll = juce::jlimit (0.0f, juce::jmax (0.0f, content - view), scroll);
}

void BandTable::commit()
{
    if (! editor.isVisible()) return;
    editor.setVisible (false);
    const auto text = editor.getText().trim();
    // getValueForText gives the normalised value; setParam takes the plain one
    if (auto* p = paramFor (editBand, editCol); p != nullptr && text.isNotEmpty())
        BandModel::setParam (*p, p->convertFrom0to1 (p->getValueForText (text)));
}

void BandTable::refresh()
{
    bool changed = false;
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto band = model.get (b);
        if (band != shown[(size_t) b]) { shown[(size_t) b] = band; changed = true; }
        const float live = band.used && band.dynamic ? model.processor().getBandOffsetDb (b) : 0.0f;
        if (std::abs (live - liveShown[(size_t) b]) > 0.05f) { liveShown[(size_t) b] = live; changed = true; }
    }
    if (changed) { if (! dragging) rebuildRows(); repaint(); }
}

juce::Rectangle<float> BandTable::cell (int row, int col) const
{
    return { colX[(size_t) col], kHeadH + (float) row * kRowH - scroll, colW[(size_t) col], kRowH };
}

bool BandTable::hit (juce::Point<float> p, int& row, int& col) const
{
    if (p.y < kHeadH) return false;
    row = (int) ((p.y - kHeadH + scroll) / kRowH);
    if (row < 0 || row >= (int) rows.size()) return false;
    for (int c = 0; c < numCols; ++c)
        if (p.x >= colX[(size_t) c] && p.x < colX[(size_t) c] + colW[(size_t) c]) { col = c; return true; }
    return false;
}

juce::RangedAudioParameter* BandTable::paramFor (int band, int col) const
{
    if (band < 0) return nullptr;
    switch (col)
    {
        case cOn: return model.param (band, ids::on);
        case cShape: return model.param (band, ids::shape);
        case cFreq: return model.param (band, ids::freq);
        case cGain: return model.param (band, ids::gain);
        case cQ: return model.param (band, ids::q);
        case cSlope: return model.param (band, ids::slope);
        case cPlace: return model.param (band, ids::place);
        case cDyn: return model.param (band, ids::dyn);
        case cThresh: return model.param (band, ids::thresh);
        case cRange: return model.param (band, ids::range);
        case cRatio: return model.param (band, ids::ratio);
        case cAttack: return model.param (band, ids::attack);
        case cRelease: return model.param (band, ids::release);
        default: return nullptr;
    }
}

void BandTable::paint (juce::Graphics& g)
{
    Theme::panel (g, getLocalBounds().toFloat());
    g.setFont (Theme::caps (8.5f, 0.06f));
    g.setColour (Theme::textDim);
    for (int c = 0; c < numCols; ++c)
        g.drawText (kHeads[c], juce::Rectangle<float> (colX[(size_t) c], 4.0f, colW[(size_t) c], kHeadH - 6.0f), juce::Justification::centred, false);
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (8.0f, kHeadH - 1.0f, (float) getWidth() - 16.0f, 1.0f));

    juce::Graphics::ScopedSaveState clip (g);
    g.reduceClipRegion (juce::Rectangle<int> (0, (int) kHeadH, getWidth(), getHeight() - (int) kHeadH));
    if (rows.empty())
    {
        g.setFont (Theme::font (12.0f));
        g.setColour (Theme::textDim);
        g.drawText ("No bands yet. Double-click the display to add one.", getLocalBounds().toFloat().withTrimmedTop (kHeadH),
                    juce::Justification::centred, false);
        return;
    }
    for (int r = 0; r < (int) rows.size(); ++r)
    {
        const int b = rows[(size_t) r];
        const auto& band = shown[(size_t) b];
        const auto rowArea = juce::Rectangle<float> (6.0f, cell (r, 0).getY(), (float) getWidth() - 12.0f, kRowH);
        if (state.isSelected (b))
        {
            g.setColour (Theme::bg3);
            g.fillRoundedRectangle (rowArea.reduced (0.0f, 1.0f), 3.0f);
        }
        const float alpha = band.on ? 1.0f : 0.45f;
        for (int c = 0; c < numCols; ++c)
        {
            const auto area = cell (r, c);
            juce::String t;
            juce::Colour col = Theme::text.withMultipliedAlpha (alpha);
            const bool gainApplies = vernier::dsp::usesGain (band.shape), qApplies = vernier::dsp::usesQ (band.shape);
            const bool dynCol = c >= cThresh && c <= cRelease;
            switch (c)
            {
                case cNum:
                    g.setColour (Theme::band (b));
                    g.fillEllipse (juce::Rectangle<float> (14.0f, 14.0f).withCentre (area.getCentre()));
                    g.setFont (Theme::font (8.5f, true));
                    g.setColour (Theme::plotBg);
                    g.drawText (juce::String (b + 1), area, juce::Justification::centred, false);
                    continue;
                case cOn: case cDyn:
                {
                    const bool on = c == cOn ? band.on : band.dynamic;
                    Theme::led (g, area.getCentre(), 6.0f, c == cOn ? Theme::band (b) : Theme::lamp, on ? 1.0f : 0.0f);
                    continue;
                }
                case cShape: t = vparams::shapeNames()[(int) band.shape]; break;
                case cFreq: t = vparams::freqText (band.freq); break;
                case cGain: t = gainApplies ? vparams::dbText (band.gain) : juce::String ("-"); if (! gainApplies) col = Theme::textFaint; break;
                case cQ: t = qApplies ? juce::String (band.q, band.q < 1.0f ? 2 : 1) : juce::String ("-"); if (! qApplies) col = Theme::textFaint; break;
                case cSlope: t = vernier::dsp::usesSlope (band.shape) ? vparams::slopeNames()[(int) band.slope].upToFirstOccurrenceOf (" dB", false, false) : juce::String ("-"); break;
                case cPlace: t = vparams::placeNames()[(int) band.place]; break;
                case cThresh: t = juce::String (band.thresh, 1); break;
                case cRange: t = vparams::dbText (band.range); break;
                case cRatio: t = band.ratio >= 19.95f ? juce::String ("inf") : juce::String (band.ratio, 1); break;
                case cAttack: t = juce::String (band.attack, band.attack < 10.0f ? 1 : 0); break;
                case cRelease: t = juce::String ((int) std::lround (band.release)); break;
                case cLive: t = band.dynamic ? vparams::dbText (liveShown[(size_t) b]) : juce::String ("-"); col = band.dynamic ? Theme::lamp : Theme::textFaint; break;
                default: break;
            }
            if (dynCol && ! band.dynamic) col = Theme::textFaint;
            g.setFont (Theme::font (11.0f));
            g.setColour (col);
            g.drawText (t, area.reduced (2.0f, 0.0f), juce::Justification::centred, true);
        }
    }
}

void BandTable::mouseDown (const juce::MouseEvent& e)
{
    // a click elsewhere in the table ends the entry being typed, as focus loss would: the table takes no focus, so
    // the field keeps it through the click
    commit();
    int row = 0, col = 0;
    dragging = false;
    dragBand = -1;
    if (! hit (e.position, row, col)) return;
    const int b = rows[(size_t) row];
    if (! state.isSelected (b) || state.multi.size() > 1) state.select (b);
    const auto band = shown[(size_t) b];

    if (col == cOn) { model.set (b, ids::on, band.on ? 0.0f : 1.0f); return; }
    if (col == cDyn) { model.set (b, ids::dyn, band.dynamic ? 0.0f : 1.0f); return; }
    if (col == cShape || col == cSlope || col == cPlace)
    {
        auto* p = paramFor (b, col);
        const auto& names = col == cShape ? vparams::shapeNames() : col == cSlope ? vparams::slopeNames() : vparams::placeNames();
        juce::PopupMenu m;
        const int cur = (int) std::lround (p->convertFrom0to1 (p->getValue()));
        for (int i = 0; i < names.size(); ++i) m.addItem (i + 1, names[i], true, i == cur);
        m.setLookAndFeel (&getLookAndFeel());
        juce::Component::SafePointer<BandTable> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withTargetScreenArea (localAreaToGlobal (cell (row, col).toNearestInt())),
                         [safe, b, col] (int r) { if (safe != nullptr && r > 0) BandModel::setParam (*safe->paramFor (b, col), (float) (r - 1)); });
        return;
    }
    if (auto* p = paramFor (b, col))
    {
        dragBand = b; dragCol = col;
        anchorDrag (*p, e);
    }
}

void BandTable::anchorDrag (juce::RangedAudioParameter& p, const juce::MouseEvent& e)
{
    dragStartValue = p.getValue();
    dragStartY = e.position.y;
    dragFine = e.mods.isShiftDown();
}

void BandTable::mouseDrag (const juce::MouseEvent& e)
{
    if (dragBand < 0) return;
    auto* p = paramFor (dragBand, dragCol);
    if (p == nullptr) return;
    if (e.mods.isShiftDown() != dragFine) anchorDrag (*p, e);   // Shift pressed / released: on from here at the new rate, no jump
    const float dy = dragStartY - e.position.y;
    if (! dragging && std::abs (dy) < 3.0f) return;
    if (! dragging) { dragging = true; p->beginChangeGesture(); }
    p->setValueNotifyingHost (juce::jlimit (0.0f, 1.0f, dragStartValue + dy / (dragFine ? 1500.0f : 200.0f)));
}

void BandTable::mouseUp (const juce::MouseEvent&)
{
    if (dragging && dragBand >= 0)
        if (auto* p = paramFor (dragBand, dragCol)) p->endChangeGesture();
    dragging = false;
    dragBand = -1;
    rebuildRows();
}

void BandTable::mouseDoubleClick (const juce::MouseEvent& e)
{
    commit();   // (the entry open before goes in before the field moves to this cell)
    int row = 0, col = 0;
    if (! hit (e.position, row, col)) return;
    const int b = rows[(size_t) row];
    auto* p = paramFor (b, col);
    if (p == nullptr || col == cOn || col == cDyn || col == cShape || col == cSlope || col == cPlace) return;
    editBand = b; editCol = col;
    editor.setBounds (cell (row, col).toNearestInt());
    editor.setText (p->getCurrentValueAsText(), false);
    editor.setVisible (true);
    editor.grabKeyboardFocus();
    editor.selectAll();
}

void BandTable::mouseWheelMove (const juce::MouseEvent&, const juce::MouseWheelDetails& w)
{
    scroll -= w.deltaY * 60.0f;
    clampScroll();
    repaint();
}
