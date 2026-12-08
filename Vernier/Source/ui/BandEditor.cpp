#include "BandEditor.h"

namespace ids = vparams::ids;

BandEditor::BandEditor (BandModel& m, EditorState& s) : model (m), state (s)
{
    setTitle ("Band");
    for (juce::Component* c : std::initializer_list<juce::Component*> { &shapeKey, &slopeKey, &placeKeys, &onKey, &dynKey, &soloKey,
                                                                        &deleteKey, &prevKey, &nextKey, &scKeys, &belowKeys, &freq, &gain,
                                                                        &q, &thresh, &range, &ratio, &attack, &release })
        addAndMakeVisible (c);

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
        model.endEdit ("Delete band " + juce::String (b + 1));
        if (model.processor().getSoloBand() == b) model.processor().setSoloBand (-1);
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
    state.removeChangeListener (this);
}

void BandEditor::bind()
{
    const int b = state.selected;
    if (b == bound) { repaint(); return; }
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
    const int b = state.selected;
    const bool has = b >= 0;
    for (juce::Component* c : std::initializer_list<juce::Component*> { &shapeKey, &slopeKey, &placeKeys, &onKey, &dynKey, &soloKey,
                                                                        &deleteKey, &scKeys, &belowKeys })
        c->setEnabled (has);
    if (has)
    {
        const auto band = model.get (b);
        slopeKey.setEnabled (vernier::dsp::usesSlope (band.shape));
        gain.setDimmed (! vernier::dsp::usesGain (band.shape));
        q.setDimmed (! vernier::dsp::usesQ (band.shape));
        const bool dyn = band.dynamic;
        for (auto* k : { &thresh, &range, &ratio, &attack, &release }) k->setDimmed (! dyn);
        scKeys.setEnabled (dyn);
        belowKeys.setEnabled (dyn);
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
    return { 500.0f, (float) getHeight() - 22.0f, (float) getWidth() - 516.0f, 6.0f };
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
