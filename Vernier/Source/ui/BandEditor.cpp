#include "BandEditor.h"

namespace ids = vparams::ids;

BandEditor::BandEditor (BandModel& m, EditorState& s) : model (m), state (s)
{
    setTitle ("Band");
    for (juce::Component* c : std::initializer_list<juce::Component*> { &shapeKey, &slopeKey, &placeKeys, &onKey, &dynKey, &soloKey,
                                                                        &deleteKey, &prevKey, &nextKey, &scKeys, &belowKeys, &freq, &gain,
                                                                        &q, &thresh, &range, &ratio, &attack, &release, &autoKey })
        addAndMakeVisible (c);
    autoKey.setTooltip ("Auto threshold: play the track while AUTO is lit. The threshold settles where only the louder "
                        "moments of this band cross it (ABOVE) or only the quieter ones (BELOW). Click again to keep it; "
                        "setting THRESH yourself also ends it.");
    autoKey.onToggle = [this] { setAutoLearning (autoBand < 0); };
    // turning THRESH takes the threshold back from the learn, before the knob's own gesture begins
    thresh.onEditStart = [this] { if (autoBand >= 0) setAutoLearning (false); };

    soloKey.setTooltip ("Listen to this band's region only (S). Click again to stop.");
    deleteKey.setTooltip ("Remove this band (Delete).");
    prevKey.setTooltip ("Previous band");
    nextKey.setTooltip ("Next band");
    dynKey.setTooltip ("Dynamic: the band's gain moves toward Gain + Range while the level at its frequencies is past the threshold.");
    scKeys.setTitle ("Side-chain source");
    belowKeys.setTitle ("Dynamic direction");
    thresh.setTooltip ("Level (dBFS) of the band's own frequencies at which the band starts to move.");
    range.setTooltip ("How far the band's gain can move: negative cuts as the level rises, positive boosts.");
    ratio.setTooltip ("How fast the gain moves past the threshold (inf: straight to the full range).");

    soloKey.onClick = [this]
    {
        auto& p = model.processor();
        if (state.selected >= 0) p.setSoloBand (p.getSoloBand() == state.selected ? -1 : state.selected);
    };
    deleteKey.onClick = [this]
    {
        if (state.selected < 0) return;
        const int b = state.selected;
        model.beginEdit();
        model.resetBand (b);
        model.endEdit ("Delete band " + juce::String (b + 1));   // (a solo on it ends with it: BandModel::resetBand)
        state.select (-1);
    };
    auto step = [this] (int dir)
    {
        // next / previous used band, by frequency order
        std::vector<std::pair<float, int>> used;
        for (int b = 0; b < vparams::kNumBands; ++b) { auto band = model.get (b); if (band.used) used.push_back ({ band.freq, b }); }
        if (used.empty()) return;
        std::sort (used.begin(), used.end());
        int pos = 0;
        for (int i = 0; i < (int) used.size(); ++i) if (used[(size_t) i].second == state.selected) pos = i;
        pos = (pos + dir + (int) used.size()) % (int) used.size();
        state.select (used[(size_t) pos].second);
    };
    prevKey.onClick = [step] { step (-1); };
    nextKey.onClick = [step] { step (1); };

    state.addChangeListener (this);
    bind();
}

BandEditor::~BandEditor()
{
    setAutoLearning (false);
    state.removeChangeListener (this);
}

void BandEditor::setAutoLearning (bool on)
{
    if (on && (state.selected < 0 || ! model.get (state.selected).dynamic)) on = false;
    // the learn is one gesture on the threshold (the host sees it touched, the undo history records one step for
    // it), not a compound edit: that would fold every other edit made meanwhile into the same step
    if (auto* p = std::exchange (autoParam, nullptr))
    {
        p->removeListener (this);   // (first: its own end is not another edit)
        p->endChangeGesture();
    }
    autoBand = -1;
    autoLevels.clear();
    autoFrames = 0;
    if (on)
    {
        autoBand = state.selected;
        autoLevels.reserve (60 * 120);
        autoParam = model.param (autoBand, ids::thresh);
        autoParam->beginChangeGesture();
        autoParam->addListener (this);   // (after its own begin)
    }
    autoKey.setToggleState (on, juce::dontSendNotification);
}

/** Another gesture starts on the threshold being learned (the table, undo / redo, a preset, A / B, EQ match): the
    learn ends at once. Listeners hear a gesture newest first, so the learn's gesture ends before the undo history
    and the host hear the new one begin: the two never overlap, and each is its own undo step. */
void BandEditor::parameterGestureChanged (int, bool starting)
{
    if (starting && autoParam != nullptr && juce::MessageManager::existsAndIsCurrentThread())
        setAutoLearning (false);
}

void BandEditor::learnThreshold()
{
    const auto band = model.get (autoBand);
    if (! band.used || ! band.dynamic) { setAutoLearning (false); return; }
    const float level = model.processor().getBandLevelDb (autoBand);
    if (level > -90.0f && autoLevels.size() < autoLevels.capacity()) autoLevels.push_back (level);   // ignore silence
    if (++autoFrames % 6 != 0 || autoLevels.size() < 30) return;
    // ABOVE: the band should move on the loudest ~20 % of the time; BELOW: on the quietest ~20 %
    auto sorted = autoLevels;
    const auto k = (size_t) ((double) (sorted.size() - 1) * (band.below ? 0.2 : 0.8));
    std::nth_element (sorted.begin(), sorted.begin() + (long) k, sorted.end());
    model.setInGesture (autoBand, ids::thresh, juce::jlimit (-80.0f, 0.0f, std::round (sorted[k] * 2.0f) * 0.5f));   // the learn's gesture
}

void BandEditor::bind()
{
    const int b = state.selected;
    if (b == bound) { repaint(); return; }
    if (autoBand >= 0) setAutoLearning (false);   // a learn belongs to the band it started on
    bound = b;
    auto p = [this, b] (const char* id) { return b >= 0 ? model.param (b, id) : nullptr; };
    shapeKey.setParameter (p (ids::shape), vparams::shapeNames());
    slopeKey.setParameter (p (ids::slope), vparams::slopeNames());
    placeKeys.setParameter (p (ids::place));
    onKey.setParameter (p (ids::on));
    dynKey.setParameter (p (ids::dyn));
    scKeys.setParameter (p (ids::sc));
    belowKeys.setParameter (p (ids::below));
    freq.setParameter (p (ids::freq));
    gain.setParameter (p (ids::gain));
    q.setParameter (p (ids::q));
    thresh.setParameter (p (ids::thresh));
    range.setParameter (p (ids::range));
    ratio.setParameter (p (ids::ratio));
    attack.setParameter (p (ids::attack));
    release.setParameter (p (ids::release));
    const auto colour = b >= 0 ? Theme::band (b) : Theme::textFaint;
    onKey.setLedColour (colour);
    refresh();
    repaint();
}

void BandEditor::refresh()
{
    if (state.selected != bound) { bind(); return; }   // (the change message is asynchronous)
    const int b = state.selected;
    const bool has = b >= 0;
    for (juce::Component* c : std::initializer_list<juce::Component*> { &shapeKey, &slopeKey, &placeKeys, &onKey, &dynKey, &soloKey,
                                                                        &deleteKey, &scKeys, &belowKeys, &autoKey })
        c->setEnabled (has);
    if (has)
    {
        const auto band = model.get (b);
        const bool slopeUsed = vernier::dsp::usesSlope (band.shape);
        slopeKey.setEnabled (slopeUsed);
        if (slopeUsed != slopeShownUsed)
        {
            slopeShownUsed = slopeUsed;
            slopeKey.setText (slopeUsed ? juce::String() : juce::String (juce::CharPointer_UTF8 ("\xe2\x80\x94")));   // em dash: not used by this shape
        }
        gain.setDimmed (! vernier::dsp::usesGain (band.shape));
        q.setDimmed (! vernier::dsp::usesQ (band.shape));
        const bool dyn = band.dynamic;
        for (auto* k : { &thresh, &range, &ratio, &attack, &release }) k->setDimmed (! dyn);
        scKeys.setEnabled (dyn);
        belowKeys.setEnabled (dyn);
        autoKey.setEnabled (dyn);
        if (autoBand >= 0) learnThreshold();
        soloKey.setLit (model.processor().getSoloBand() == b);

        const float level = band.dynamic ? model.processor().getBandLevelDb (b) : -120.0f;
        const float offset = band.dynamic ? model.processor().getBandOffsetDb (b) : 0.0f;
        if (std::abs (level - levelShown) > 0.3f || std::abs (offset - offsetShown) > 0.05f)
        {
            levelShown = level; offsetShown = offset;
            repaint (meterArea().expanded (2.0f, 14.0f).toNearestInt());
        }
    }
}

juce::Rectangle<float> BandEditor::meterArea() const
{
    return { 572.0f, (float) getHeight() - 22.0f, (float) getWidth() - 588.0f, 6.0f };
}

void BandEditor::resized()
{
    prevKey.setBounds (100, 8, 22, 20);
    nextKey.setBounds (124, 8, 22, 20);
    soloKey.setBounds (352, 8, 60, 20);
    deleteKey.setBounds (416, 8, 66, 20);

    shapeKey.setBounds (14, 38, 150, 36);
    slopeKey.setBounds (170, 38, 84, 36);
    placeKeys.setBounds (14, 82, 240, 26);
    onKey.setBounds (14, 116, 76, 24);

    freq.setBounds (264, 36, 72, 100);
    gain.setBounds (338, 36, 72, 100);
    q.setBounds (412, 36, 72, 100);

    dynKey.setBounds (500, 8, 104, 24);
    scKeys.setBounds (610, 8, 84, 24);
    belowKeys.setBounds (700, 8, (int) getWidth() - 714, 24);
    const int kw = ((int) getWidth() - 500 - 14) / 5;
    int x = 500;
    for (auto* k : { &thresh, &range, &ratio, &attack, &release }) { k->setBounds (x, 40, kw, 92); x += kw; }
    autoKey.setBounds (500, getHeight() - 34, 62, 22);
}

void BandEditor::paint (juce::Graphics& g)
{
    Theme::panel (g, getLocalBounds().toFloat());
    const int b = state.selected;

    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    if (b < 0)
    {
        g.drawText ("BAND", juce::Rectangle<float> (16.0f, 8.0f, 80.0f, 20.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (12.0f));
        g.drawText ("Select a band, or double-click the display to add one.", juce::Rectangle<float> (14.0f, 140.0f, 470.0f, 20.0f),
                    juce::Justification::centredLeft, false);
    }
    else
    {
        g.setColour (Theme::band (b));
        g.fillEllipse (juce::Rectangle<float> (10.0f, 10.0f).withCentre ({ 21.0f, 18.0f }));
        g.setColour (Theme::text);
        g.drawText ("BAND " + juce::String (b + 1), juce::Rectangle<float> (32.0f, 8.0f, 66.0f, 20.0f), juce::Justification::centredLeft, false);
    }

    // dynamics section frame + live meter
    g.setColour (Theme::line);
    g.fillRect (juce::Rectangle<float> (492.0f, 10.0f, 1.0f, (float) getHeight() - 20.0f));
    const auto m = meterArea();
    g.setFont (Theme::caps (8.5f, 0.06f));
    g.setColour (Theme::textDim);
    g.drawText ("LEVEL", m.withY (m.getY() - 13.0f).withHeight (11.0f), juce::Justification::centredLeft, false);
    if (b >= 0 && model.get (b).dynamic)
    {
        const auto band = model.get (b);
        const auto toX = [&m] (float db) { return m.getX() + m.getWidth() * juce::jlimit (0.0f, 1.0f, (db + 80.0f) / 80.0f); };
        Theme::segmentRow (g, m, 40, juce::jlimit (0.0f, 40.0f, (levelShown + 80.0f) / 2.0f), Theme::good, 1.0f);
        g.setColour (Theme::lamp);
        g.fillRect (juce::Rectangle<float> (toX (band.thresh) - 1.0f, m.getY() - 3.0f, 2.0f, m.getHeight() + 6.0f));
        g.setColour (Theme::text);
        g.setFont (Theme::font (10.5f));
        g.drawText ("gain change " + vparams::dbText (offsetShown), m.withY (m.getY() - 13.0f).withHeight (11.0f), juce::Justification::centredRight, false);
    }
}
