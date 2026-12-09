#include "ToolsPanel.h"
#include "../dsp/CurveFit.h"

namespace
{
    using Registry = vernier::dsp::InstanceRegistry;
    constexpr int kBins = vernier::dsp::kRegistryBins;

    std::array<double, kBins> binFreqs()
    {
        std::array<double, kBins> f {};
        for (int i = 0; i < kBins; ++i) f[(size_t) i] = vernier::dsp::binFrequency (i);
        return f;
    }
}

ToolsPanel::ToolsPanel (BandModel& m, EditorState& s, EqDisplay& d)
    : model (m), state (s), display (d), proc (m.processor())
{
    setTitle ("Tools");
    for (juce::Component* c : std::initializer_list<juce::Component*> { &sourceKeys, &instanceKey, &learnKey, &amountKeys, &bandsKeys,
                                                                        &smoothKeys, &applyKey, &resetKey, &otherKey, &carveKey })
        addChildComponent (c);
    sourceKeys.setSelected (0);
    amountKeys.setSelected (3);
    bandsKeys.setSelected (2);
    smoothKeys.setSelected (1);
    instanceKey.onMenu = [this] { pickInstance (true); };
    otherKey.onMenu = [this] { pickInstance (false); };
    learnKey.onToggle = [this]
    {
        learning = ! learning;
        learnKey.setToggleState (learning, juce::dontSendNotification);
        if (learning) { framesCur = framesRef = 0; learnedSeconds = 0.0; sumCur.fill (0.0); sumRef.fill (0.0); }
        repaint();
    };
    resetKey.onClick = [this]
    {
        learning = false; learnKey.setToggleState (false, juce::dontSendNotification);
        framesCur = framesRef = 0; learnedSeconds = 0.0; sumCur.fill (0.0); sumRef.fill (0.0);
        display.setCollisions ({}, {});
        display.setPreview ({}, {});
        repaint();
    };
    applyKey.onClick = [this] { applyMatch(); };
    carveKey.onClick = [this] { carve(); };
    sourceKeys.onChange = [this] (int) { resetKey.onClick(); updateReferenceKey(); repaint(); };
    learnKey.setTooltip ("Play both: this track and the reference. LEARN averages their spectra while it is lit.");
    applyKey.setTooltip ("Replace the bands with the match (one undo step).");
    carveKey.setTooltip ("Add a gentle cut where the two tracks mask each other the most.");
}

void ToolsPanel::setTool (Tool t)
{
    tool = t;
    const bool match = t == Tool::match, coll = t == Tool::collisions;
    for (juce::Component* c : std::initializer_list<juce::Component*> { &sourceKeys, &instanceKey, &learnKey, &amountKeys, &bandsKeys,
                                                                        &smoothKeys, &applyKey, &resetKey })
        c->setVisible (match);
    otherKey.setVisible (coll);
    carveKey.setVisible (coll);
    if (! coll) display.setCollisions ({}, {});
    if (! match) display.setPreview ({}, {});
    if (! match) { learning = false; learnKey.setToggleState (false, juce::dontSendNotification); }
    updateReferenceKey();
    frame = 5;   // the collision view computes on the next frame
    setVisible (t != Tool::none);
    resized();
    repaint();
}

void ToolsPanel::updateReferenceKey()
{
    // the reference picker only means something for INSTANCE; with SIDE-CHAIN it says where the reference comes from
    const bool instance = sourceKeys.getSelected() == 1;
    instanceKey.setEnabled (instance);
    if (! instance)
        instanceKey.setText (proc.isSidechainConnected() ? "Side-chain input" : "Side-chain input (not connected)");
    else if (matchInstance < 0)
        instanceKey.setText (others().empty() ? "No other VERNIER in this session" : "Choose a track");
    else
        instanceKey.setText (matchInstanceName);
}

std::vector<Registry::Entry> ToolsPanel::others() const
{
    return Registry::instance().others (proc.getRegistryId(), juce::Time::getMillisecondCounterHiRes() * 0.001);
}

void ToolsPanel::pickInstance (bool forMatch)
{
    const auto list = others();
    juce::PopupMenu m;
    if (list.empty()) m.addItem (-1, "No other VERNIER in this session", false);
    for (const auto& e : list)
        m.addItem (e.id + 1, juce::String (e.name), true, e.id == (forMatch ? matchInstance : collideWith));
    m.setLookAndFeel (&getLookAndFeel());
    juce::Component::SafePointer<ToolsPanel> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (forMatch ? (juce::Component*) &instanceKey : (juce::Component*) &otherKey),
                     [safe, forMatch, list] (int r)
    {
        if (safe == nullptr || r <= 0) return;
        for (const auto& e : list)
            if (e.id == r - 1)
            {
                if (forMatch) { safe->matchInstance = e.id; safe->matchInstanceName = e.name; safe->instanceKey.setText (e.name); safe->sourceKeys.setSelected (1); }
                else { safe->collideWith = e.id; safe->collideName = e.name; safe->otherKey.setText (e.name); }
            }
        safe->repaint();
    });
}

void ToolsPanel::learnFrame()
{
    // this track: the input spectrum; the reference: the side-chain or the other instance's input spectrum
    const auto f = binFreqs();
    std::array<float, kBins> cur {}, ref {};
    auto& hub = proc.getAnalysis();
    if (! hub.hasSignal (VernierAudioProcessor::AnalysisHub::pre)) return;
    hub.analyzer (VernierAudioProcessor::AnalysisHub::pre).renderRaw (f.data(), kBins, cur.data());
    bool haveRef = false;
    if (sourceKeys.getSelected() == 0)
    {
        if (proc.isSidechainConnected() && hub.hasSignal (VernierAudioProcessor::AnalysisHub::sidechain))
        {
            hub.analyzer (VernierAudioProcessor::AnalysisHub::sidechain).renderRaw (f.data(), kBins, ref.data());
            haveRef = true;
        }
    }
    else
        for (const auto& e : others())
            if (e.id == matchInstance) { ref = e.pre; haveRef = true; }

    for (int i = 0; i < kBins; ++i) sumCur[(size_t) i] += cur[(size_t) i];
    ++framesCur;
    if (haveRef)
    {
        for (int i = 0; i < kBins; ++i) sumRef[(size_t) i] += ref[(size_t) i];
        ++framesRef;
    }
    learnedSeconds += 1.0 / 60.0;
}

void ToolsPanel::applyMatch()
{
    if (framesCur < 30 || framesRef < 30) return;
    const auto f = binFreqs();
    std::array<float, kBins> cur {}, ref {};
    for (int i = 0; i < kBins; ++i)
    {
        cur[(size_t) i] = (float) (sumCur[(size_t) i] / framesCur);
        ref[(size_t) i] = (float) (sumRef[(size_t) i] / framesRef);
    }
    static const double amounts[] = { 0.25, 0.5, 0.75, 1.0 };
    static const int bands[] = { 6, 9, 12, 16 };
    static const double smooth[] = { 1.0 / 6.0, 1.0 / 3.0, 1.0 };
    std::array<double, kBins> target {};
    vernier::dsp::matchTarget (f.data(), cur.data(), ref.data(), kBins, smooth[smoothKeys.getSelected()],
                               amounts[amountKeys.getSelected()], 18.0, target.data());
    vernier::dsp::FitOptions opt;
    opt.maxBands = bands[bandsKeys.getSelected()];
    std::array<vernier::dsp::BandSpec, 24> fitted {};
    const int n = vernier::dsp::fitCurve (f.data(), target.data(), kBins, proc.getSampleRateForUi(), opt, fitted.data());

    model.beginEdit();
    for (int b = 0; b < vparams::kNumBands; ++b) model.resetBand (b);
    for (int k = 0; k < n; ++k)
        model.addBand (fitted[(size_t) k].shape, (float) fitted[(size_t) k].freq, (float) fitted[(size_t) k].gainDb,
                       (float) fitted[(size_t) k].q, fitted[(size_t) k].slope);
    model.endEdit ("EQ match");
    display.setPreview ({}, {});
    state.select (-1);
    learning = false;
    learnKey.setToggleState (false, juce::dontSendNotification);
}

void ToolsPanel::carve()
{
    if (severity.empty()) return;
    int best = -1;
    float bestS = 0.2f;
    for (int i = 0; i < (int) severity.size(); ++i) if (severity[(size_t) i] > bestS) { bestS = severity[(size_t) i]; best = i; }
    if (best < 0) return;
    // width of the masking region around the peak (half the peak severity) -> Q
    int lo = best, hi = best;
    while (lo > 0 && severity[(size_t) lo - 1] > bestS * 0.5f) --lo;
    while (hi < (int) severity.size() - 1 && severity[(size_t) hi + 1] > bestS * 0.5f) ++hi;
    const double fLo = vernier::dsp::binFrequency (lo), fHi = vernier::dsp::binFrequency (hi);
    const double octaves = std::max (0.3, std::log2 (fHi / fLo));
    const double q = juce::jlimit (0.5, 6.0, std::sqrt (std::pow (2.0, octaves)) / (std::pow (2.0, octaves) - 1.0));
    model.beginEdit();
    const int b = model.addBand (vernier::dsp::Shape::bell, (float) std::sqrt (fLo * fHi), -3.0f, (float) q);
    model.endEdit ("Carve for " + collideName);
    if (b >= 0) state.select (b);
}

void ToolsPanel::refresh()
{
    if (tool == Tool::match)
    {
        if (frame % 30 == 0) updateReferenceKey();   // connections and instances come and go
        if (learning) { learnFrame(); if (++frame % 6 == 0) repaint(); }
        const bool ready = framesCur >= 30 && framesRef >= 30;
        applyKey.setEnabled (ready);
        if (ready && frame % 12 == 0)
        {
            // preview the target on the display
            const auto f = binFreqs();
            std::array<float, kBins> cur {}, ref {};
            for (int i = 0; i < kBins; ++i) { cur[(size_t) i] = (float) (sumCur[(size_t) i] / framesCur); ref[(size_t) i] = (float) (sumRef[(size_t) i] / framesRef); }
            static const double amounts[] = { 0.25, 0.5, 0.75, 1.0 };
            static const double smooth[] = { 1.0 / 6.0, 1.0 / 3.0, 1.0 };
            std::vector<double> target ((size_t) kBins);
            vernier::dsp::matchTarget (f.data(), cur.data(), ref.data(), kBins, smooth[smoothKeys.getSelected()],
                                       amounts[amountKeys.getSelected()], 18.0, target.data());
            display.setPreview (std::vector<double> (f.begin(), f.end()), std::move (target));
        }
        if (! learning) ++frame;
    }
    else if (tool == Tool::collisions)
    {
        if (++frame % 6 != 0) return;   // 10 Hz is plenty
        severity.clear();
        bool found = false;
        for (const auto& e : others())
            if (e.id == collideWith)
            {
                found = true;
                std::array<float, kBins> mine {};
                const auto f = binFreqs();
                proc.getAnalysis().analyzer (VernierAudioProcessor::AnalysisHub::post).renderRaw (f.data(), kBins, mine.data());
                severity.assign ((size_t) kBins, 0.0f);
                vernier::dsp::collisionSeverity (mine.data(), e.post.data(), kBins, severity.data());
            }
        if (! found) { collideWith = -1; otherKey.setText (others().empty() ? "No other VERNIER in this session" : "Choose a track"); }
        carveKey.setEnabled (! severity.empty());
        display.setCollisions (severity, collideName);
        repaint();
    }
}

void ToolsPanel::resized()
{
    const int w = getWidth() - 24;
    if (tool == Tool::match)
    {
        sourceKeys.setBounds (12, 36, w, 24);
        instanceKey.setBounds (12, 66, w, 34);
        learnKey.setBounds (12, 110, (w - 6) / 2, 26);
        resetKey.setBounds (18 + (w - 6) / 2, 110, (w - 6) / 2, 26);
        amountKeys.setBounds (12, 180, w, 24);
        bandsKeys.setBounds (12, 226, w, 24);
        smoothKeys.setBounds (12, 272, w, 24);
        applyKey.setBounds (12, getHeight() - 40, w, 28);
    }
    else if (tool == Tool::collisions)
    {
        otherKey.setBounds (12, 36, w, 34);
        carveKey.setBounds (12, getHeight() - 40, w, 28);
    }
}

void ToolsPanel::paint (juce::Graphics& g)
{
    Theme::panel (g, getLocalBounds().toFloat());
    g.setFont (Theme::label());
    g.setColour (Theme::textDim);
    auto caption = [&] (const char* t, int y)
    {
        g.setFont (Theme::caps (9.0f, 0.08f));
        g.setColour (Theme::textDim);
        g.drawText (t, juce::Rectangle<float> (12.0f, (float) y, (float) getWidth() - 24.0f, 12.0f), juce::Justification::centredLeft, false);
    };
    if (tool == Tool::match)
    {
        g.drawText ("EQ MATCH", juce::Rectangle<float> (14.0f, 10.0f, 200.0f, 18.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (10.5f));
        g.setColour (Theme::textDim);
        const juce::String status = framesCur == 0 ? juce::String ("Play this track and the reference, then LEARN.")
                                  : framesRef == 0 ? juce::String ("No reference signal yet.")
                                  : "Learned " + juce::String (learnedSeconds, 1) + " s";
        g.drawText (status, juce::Rectangle<float> (12.0f, 142.0f, (float) getWidth() - 24.0f, 18.0f), juce::Justification::centredLeft, false);
        caption ("AMOUNT", 166);
        caption ("BANDS", 212);
        caption ("SMOOTHING", 258);
    }
    else if (tool == Tool::collisions)
    {
        g.drawText ("COLLISIONS", juce::Rectangle<float> (14.0f, 10.0f, 200.0f, 18.0f), juce::Justification::centredLeft, false);
        g.setFont (Theme::font (10.5f));
        g.setColour (Theme::textDim);
        g.drawFittedText ("Red on the display: frequencies where this track and the other are both loud and close in level, "
                          "so they mask each other. Other VERNIER instances in this session appear in the list.",
                          juce::Rectangle<int> (12, 80, getWidth() - 24, 70), juce::Justification::topLeft, 5, 1.0f);
        float worst = 0.0f; int at = -1;
        for (int i = 0; i < (int) severity.size(); ++i) if (severity[(size_t) i] > worst) { worst = severity[(size_t) i]; at = i; }
        if (at >= 0 && worst > 0.2f)
        {
            g.setColour (Theme::text);
            g.drawText ("Worst: " + vparams::freqText ((float) vernier::dsp::binFrequency (at)), juce::Rectangle<float> (12.0f, 156.0f, (float) getWidth() - 24.0f, 18.0f),
                        juce::Justification::centredLeft, false);
        }
    }
}
