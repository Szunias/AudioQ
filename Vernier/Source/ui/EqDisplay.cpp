#include "EqDisplay.h"
#include "Theme.h"

namespace
{
    using vernier::dsp::Shape;
    using vernier::dsp::Slope;
    using vernier::Placement;
    namespace ids = vparams::ids;

    constexpr float kNodeR = 7.5f;
    constexpr float kLeftAxis = 34.0f, kRightAxis = 40.0f, kBottomAxis = 18.0f, kTopPad = 6.0f;

    bool gainNode (Shape s) noexcept { return vernier::dsp::usesGain (s); }

    juce::String placeShort (Placement p)
    {
        switch (p)
        {
            case Placement::left: return "L";
            case Placement::right: return "R";
            case Placement::mid: return "M";
            case Placement::side: return "S";
            case Placement::stereo: case Placement::numPlacements: break;
        }
        return {};
    }
}

//==============================================================================
EqDisplay::EqDisplay (BandModel& m, EditorState& s)
    : model (m), state (s), proc (m.processor())
{
    setOpaque (true);
    setWantsKeyboardFocus (true);
    setTitle ("EQ display");
    setDescription ("Frequency response and spectrum. Double-click to add a band, drag a band to move it.");
    for (int i = 0; i < kPoints; ++i)
        freqs[(size_t) i] = kMinHz * std::pow (kMaxHz / kMinHz, (double) i / (kPoints - 1));
    state.addChangeListener (this);
}

EqDisplay::~EqDisplay()
{
    // the editor closing mid-drag: end the host gestures and the undo step, or the undo history would stay inside
    // the open step for good
    if (drag == Drag::node) endNodeDrag();
    state.removeChangeListener (this);
}

void EqDisplay::resized()
{
    plot = getLocalBounds().toFloat().withTrimmedLeft (kLeftAxis).withTrimmedRight (kRightAxis)
                                     .withTrimmedBottom (kBottomAxis).withTrimmedTop (kTopPad);
}

void EqDisplay::setRangeDb (float r)
{
    rangeDb = juce::jlimit (3.0f, 30.0f, r);
    repaint();
}

void EqDisplay::setCollisions (std::vector<float> severity, juce::String otherName)
{
    collisionSeverity = std::move (severity);
    collisionName = std::move (otherName);
    repaint();
}

//==============================================================================
// mapping

float EqDisplay::xForFreq (double f) const noexcept
{
    return plot.getX() + plot.getWidth() * (float) (std::log (juce::jlimit (kMinHz, kMaxHz, f) / kMinHz) / std::log (kMaxHz / kMinHz));
}

double EqDisplay::freqForX (float x) const noexcept
{
    const double t = juce::jlimit (0.0, 1.0, (double) ((x - plot.getX()) / juce::jmax (1.0f, plot.getWidth())));
    return kMinHz * std::pow (kMaxHz / kMinHz, t);
}

float EqDisplay::yForGain (double db) const noexcept
{
    const float half = plot.getHeight() * 0.5f - 10.0f;
    return plot.getCentreY() - (float) (db / rangeDb) * half;
}

double EqDisplay::gainForY (float y) const noexcept
{
    const float half = plot.getHeight() * 0.5f - 10.0f;
    return (double) ((plot.getCentreY() - y) / half) * rangeDb;
}

float EqDisplay::yForLevel (double dbfs) const noexcept
{
    return plot.getY() + plot.getHeight() * (float) ((6.0 - juce::jlimit (-200.0, 6.0, dbfs)) / (analyzerView.rangeDb + 6.0));
}

double EqDisplay::levelForY (float y) const noexcept
{
    return 6.0 - (double) ((y - plot.getY()) / juce::jmax (1.0f, plot.getHeight())) * (analyzerView.rangeDb + 6.0);
}

juce::String EqDisplay::noteName (double hz)
{
    if (hz <= 0.0) return {};
    static const char* const names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    const double midi = 69.0 + 12.0 * std::log2 (hz / 440.0);
    const int nearest = (int) std::lround (midi);
    const int cents = (int) std::lround ((midi - nearest) * 100.0);
    const int octave = nearest / 12 - 1;
    juce::String s = juce::String (names[((nearest % 12) + 12) % 12]) + juce::String (octave);
    if (cents != 0) s << (cents > 0 ? " +" : " ") << cents << "c";
    return s;
}

//==============================================================================
// curves

void EqDisplay::updateCurves (bool force)
{
    const auto mode = proc.getEngineMode();
    const double sr = proc.getSampleRateForUi();
    const double gs = proc.getAPVTS().getRawParameterValue (ids::gainScale)->load() / 100.0;
    if (mode != modeShown || ! vernier::dsp::same (sr, srShown) || std::abs (gs - gainScaleShown) > 1.0e-9) force = true;
    modeShown = mode; srShown = sr; gainScaleShown = gs;

    bool anyChanged = force || ! curvesValid;
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto band = model.get (b);
        const float offset = band.used && band.dynamic ? proc.getBandOffsetDb (b) : 0.0f;
        const bool changed = force || ! curvesValid || band != bandsShown[(size_t) b];
        if (changed)
        {
            bandsShown[(size_t) b] = band;
            if (band.used)
                BandModel::bandCurve (band, gs, 0.0, mode, sr, freqs.data(), kPoints, bandDb[(size_t) b].data());
            anyChanged = true;
        }
        if (band.used && band.dynamic && (changed || std::abs (offset - liveOffset[(size_t) b]) > 0.05f))
        {
            liveOffset[(size_t) b] = offset;
            BandModel::bandCurve (band, gs, offset, mode, sr, freqs.data(), kPoints, liveDb[(size_t) b].data());
            anyChanged = true;
        }
    }
    if (! anyChanged) return;
    curvesValid = true;

    // sums: the main (stereo) curve and partial sums per placement; dynamics show their live state in the sum
    for (auto& p : placeDb) p.fill (0.0f);
    placeUsed.fill (false);
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto& band = bandsShown[(size_t) b];
        if (! band.used || ! band.on) continue;
        const auto& src = band.dynamic ? liveDb[(size_t) b] : bandDb[(size_t) b];
        const int p = (int) band.place;
        placeUsed[(size_t) p] = true;
        auto& dst = placeDb[(size_t) p];
        for (int i = 0; i < kPoints; ++i) dst[(size_t) i] += src[(size_t) i];
    }
    mainDb = placeDb[0];
    repaint();
}

double EqDisplay::curveAt (const float* db, double f) noexcept
{
    const double pos = std::log (juce::jlimit (kMinHz, kMaxHz, f) / kMinHz) / std::log (kMaxHz / kMinHz) * (kPoints - 1);
    const int i = juce::jlimit (0, kPoints - 2, (int) pos);
    const double t = pos - i;
    return db[i] + (db[i + 1] - db[i]) * t;
}

void EqDisplay::currentCurve (const double* f, int n, double* outDb) const
{
    for (int k = 0; k < n; ++k) outDb[k] = curveAt (mainDb.data(), f[k]);
}

juce::Rectangle<float> EqDisplay::meterBounds() const
{
    return { (float) getWidth() - 12.0f, yForLevel (6.0), 9.0f, plot.getBottom() - yForLevel (6.0) };
}

void EqDisplay::updateMeter()
{
    // peak meter: instant attack, 24 dB/s fall; the held peak stays 1.5 s
    const double now = juce::Time::getMillisecondCounterHiRes() * 0.001;
    bool changed = false;
    for (int c = 0; c < 2; ++c)
    {
        const float peakDb = juce::Decibels::gainToDecibels (proc.takeOutputPeak (c), -120.0f);
        const float fallen = meterDb[(size_t) c] - 24.0f / 60.0f;
        const float next = std::max (peakDb, std::max (-120.0f, fallen));
        if (std::abs (next - meterDb[(size_t) c]) > 0.05f) { meterDb[(size_t) c] = next; changed = true; }
        if (peakDb >= meterHoldDb[(size_t) c] || now - meterHoldTime[(size_t) c] > 1.5)
        {
            if (std::abs (peakDb - meterHoldDb[(size_t) c]) > 0.05f) changed = true;
            meterHoldDb[(size_t) c] = peakDb;
            meterHoldTime[(size_t) c] = now;
        }
    }
    if (changed) repaint (meterBounds().expanded (1.0f, 3.0f).toNearestInt());
}

void EqDisplay::drawMeter (juce::Graphics& g)
{
    const auto r = meterBounds();
    const float bw = 4.0f;
    for (int c = 0; c < 2; ++c)
    {
        const auto bar = juce::Rectangle<float> (r.getX() + (float) c * (bw + 1.0f), r.getY(), bw, r.getHeight());
        g.setColour (Theme::plotBg);
        g.fillRect (bar);
        const float db = meterDb[(size_t) c];
        if (db > -analyzerView.rangeDb)
        {
            const float top = yForLevel (db);
            // colour by level: below -6 dBFS calm, -6 .. 0 amber, over 0 red
            const float yAmber = yForLevel (-6.0), yZero = yForLevel (0.0);
            g.setColour (Theme::good.withAlpha (0.85f));
            g.fillRect (juce::Rectangle<float>::leftTopRightBottom (bar.getX(), std::max (top, yAmber), bar.getRight(), bar.getBottom()));
            if (top < yAmber)
            {
                g.setColour (Theme::lamp);
                g.fillRect (juce::Rectangle<float>::leftTopRightBottom (bar.getX(), std::max (top, yZero), bar.getRight(), yAmber));
            }
            if (top < yZero)
            {
                g.setColour (Theme::collision);
                g.fillRect (juce::Rectangle<float>::leftTopRightBottom (bar.getX(), top, bar.getRight(), yZero));
            }
        }
        const float hold = meterHoldDb[(size_t) c];
        if (hold > -analyzerView.rangeDb)
        {
            g.setColour (hold > 0.0f ? Theme::collision : Theme::text);
            g.fillRect (juce::Rectangle<float> (bar.getX(), yForLevel (hold) - 1.0f, bw, 2.0f));
        }
    }
}

void EqDisplay::refresh()
{
    updateCurves (false);
    dropGoneBands();
    updateMeter();

    // analyser
    auto& hub = proc.getAnalysis();
    if (! analyzerView.freeze)
    {
        hub.analyzer (VernierAudioProcessor::AnalysisHub::pre).render (freqs.data(), kPoints, preDb.data());
        hub.analyzer (VernierAudioProcessor::AnalysisHub::post).render (freqs.data(), kPoints, postDb.data());
        hub.analyzer (VernierAudioProcessor::AnalysisHub::sidechain).render (freqs.data(), kPoints, scDb.data());
        numPeaks = analyzerView.resonances
                     ? hub.analyzer (VernierAudioProcessor::AnalysisHub::pre).findResonances (peaks.data(), (int) peaks.size(), 8.0)
                     : 0;
        analyzerValid = true;
    }
    repaint();
}

/** A band that went away (undo, a preset, A/B, automation) leaves the selection, so the band panel, the keys and
    drags do not edit an invisible band, and stops being soloed, so a band created in its slot later is not
    auditioned unasked. */
void EqDisplay::dropGoneBands()
{
    auto gone = [this] (int b) { return ! bandsShown[(size_t) b].used; };
    const int solo = proc.getSoloBand();
    if (solo >= 0 && solo < vparams::kNumBands && gone (solo)) proc.setSoloBand (-1);

    const bool selectedGone = state.selected >= 0 && gone (state.selected);
    if (! selectedGone && std::none_of (state.multi.begin(), state.multi.end(), gone)) return;
    auto kept = state.multi;
    kept.erase (std::remove_if (kept.begin(), kept.end(), gone), kept.end());
    if (selectedGone)
        state.setMulti (std::move (kept));   // the next selected band, if any, becomes the one the band panel shows
    else
    {
        state.multi = std::move (kept);
        state.sendChangeMessage();
    }
}

//==============================================================================
// nodes

juce::Point<float> EqDisplay::nodePosition (int b) const
{
    const auto& band = bandsShown[(size_t) b];
    const float x = xForFreq (band.freq);
    float y;
    if (gainNode (band.shape))
        y = yForGain (band.gain * gainScaleShown);
    else
    {
        // cuts, notches, band pass: on their own curve at their frequency
        const double pos = std::log (juce::jlimit (kMinHz, kMaxHz, (double) band.freq) / kMinHz) / std::log (kMaxHz / kMinHz) * (kPoints - 1);
        const int i = juce::jlimit (0, kPoints - 1, (int) std::lround (pos));
        y = yForGain (juce::jlimit (-rangeDb, rangeDb, bandDb[(size_t) b][(size_t) i]));
    }
    return { x, juce::jlimit (plot.getY() + kNodeR, plot.getBottom() - kNodeR, y) };
}

int EqDisplay::nodeAt (juce::Point<float> p) const
{
    int best = -1;
    float bestD = kNodeR + 4.0f;
    // topmost first: selected bands win ties
    for (int b = vparams::kNumBands - 1; b >= 0; --b)
    {
        if (! bandsShown[(size_t) b].used) continue;
        const float d = nodePosition (b).getDistanceFrom (p) - (state.isSelected (b) ? 1.0f : 0.0f);
        if (d < bestD) { bestD = d; best = b; }
    }
    return best;
}

/** A band already cuts within ~1/6 octave of `hz`. The markers come from the input (pre) spectrum, so a resonance
    stays marked after its cut: its marker is hidden instead, and a second click cannot stack another cut. */
bool EqDisplay::isCut (double hz) const
{
    for (const auto& band : bandsShown)
        if (band.used && band.on && std::abs (std::log2 (band.freq / hz)) < 1.0 / 6.0
            && ((gainNode (band.shape) && band.gain * gainScaleShown < 0.0) || band.shape == Shape::notch))
            return true;
    return false;
}

int EqDisplay::resonanceAt (juce::Point<float> p) const
{
    if (! analyzerView.resonances) return -1;
    for (int k = 0; k < numPeaks; ++k)
    {
        const juce::Point<float> m { xForFreq (peaks[(size_t) k].freq), yForLevel (peaks[(size_t) k].db) - 9.0f };
        if (m.getDistanceFrom (p) < 8.0f && ! isCut (peaks[(size_t) k].freq)) return k;
    }
    return -1;
}

//==============================================================================
// painting

void EqDisplay::paint (juce::Graphics& g)
{
    g.fillAll (Theme::bg1);
    g.setColour (Theme::plotBg);
    g.fillRect (plot);

    drawGrid (g);
    drawMeter (g);
    {
        juce::Graphics::ScopedSaveState s (g);
        g.reduceClipRegion (plot.toNearestInt());
        drawAnalyzer (g);
        drawCollisions (g);
        drawCurves (g);
        drawNodes (g);
        if (drag == Drag::box)
        {
            g.setColour (Theme::lamp.withAlpha (0.10f));
            g.fillRect (box);
            g.setColour (Theme::lamp.withAlpha (0.6f));
            g.drawRect (box, 1.0f);
        }
        if (! sketchPoints.empty())
        {
            juce::Path p;
            p.startNewSubPath (sketchPoints.front());
            for (auto& pt : sketchPoints) p.lineTo (pt);
            g.setColour (Theme::lamp);
            g.strokePath (p, juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }
        drawReadout (g);
    }
    g.setColour (Theme::line);
    g.drawRect (plot.expanded (0.5f), 1.0f);
}

void EqDisplay::drawGrid (juce::Graphics& g)
{
    // frequency lines
    static const double lines[] = { 20, 30, 40, 50, 60, 80, 100, 200, 300, 400, 500, 600, 800, 1000, 2000, 3000, 4000, 5000,
                                    6000, 8000, 10000, 20000 };
    static const double labelled[] = { 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000 };
    for (double f : lines)
    {
        const bool major = std::find (std::begin (labelled), std::end (labelled), f) != std::end (labelled);
        g.setColour (major ? Theme::gridStrong : Theme::grid);
        g.fillRect (juce::Rectangle<float> (std::round (xForFreq (f)), plot.getY(), 1.0f, plot.getHeight()));
    }
    g.setFont (Theme::font (9.5f));
    g.setColour (Theme::textDim);
    for (double f : labelled)
    {
        const juce::String t = f >= 1000.0 ? juce::String ((int) (f / 1000.0)) + "k" : juce::String ((int) f);
        g.drawText (t, juce::Rectangle<float> (xForFreq (f) - 20.0f, plot.getBottom() + 2.0f, 40.0f, 14.0f), juce::Justification::centred, false);
    }

    // EQ dB lines (left scale)
    const float step = rangeDb <= 3.0f ? 1.0f : rangeDb <= 6.0f ? 2.0f : rangeDb <= 12.0f ? 3.0f : 6.0f;
    for (float d = -rangeDb; d <= rangeDb + 0.01f; d += step)
    {
        const float y = std::round (yForGain (d));
        g.setColour (std::abs (d) < 0.01f ? Theme::gridStrong.brighter (0.3f) : Theme::grid);
        g.fillRect (juce::Rectangle<float> (plot.getX(), y, plot.getWidth(), 1.0f));
        g.setColour (std::abs (d) < 0.01f ? Theme::text : Theme::textDim);
        g.drawText ((d > 0 ? "+" : "") + juce::String ((int) d), juce::Rectangle<float> (0.0f, y - 7.0f, kLeftAxis - 6.0f, 14.0f),
                    juce::Justification::centredRight, false);
    }
    // analyser dBFS (right scale)
    g.setColour (Theme::textFaint);
    const float aStep = analyzerView.rangeDb > 100.0f ? 20.0f : analyzerView.rangeDb > 60.0f ? 12.0f : 6.0f;
    for (float d = 0.0f; d >= -analyzerView.rangeDb; d -= aStep)
        g.drawText (juce::String ((int) d), juce::Rectangle<float> (plot.getRight() + 4.0f, yForLevel (d) - 7.0f, kRightAxis - 6.0f, 14.0f),
                    juce::Justification::centredLeft, false);
}

juce::Path EqDisplay::curvePath (const float* db, bool closeToZero) const
{
    juce::Path p;
    for (int i = 0; i < kPoints; ++i)
    {
        const float x = xForFreq (freqs[(size_t) i]);
        const float y = juce::jlimit (plot.getY() - 40.0f, plot.getBottom() + 40.0f, yForGain (db[i]));
        if (i == 0) p.startNewSubPath (x, y); else p.lineTo (x, y);
    }
    if (closeToZero)
    {
        p.lineTo (xForFreq (freqs[kPoints - 1]), yForGain (0.0));
        p.lineTo (xForFreq (freqs[0]), yForGain (0.0));
        p.closeSubPath();
    }
    return p;
}

void EqDisplay::drawAnalyzer (juce::Graphics& g)
{
    if (! analyzerValid) return;
    auto spectrum = [&] (const std::array<float, kPoints>& db, bool fill)
    {
        juce::Path p;
        for (int i = 0; i < kPoints; ++i)
        {
            const float x = xForFreq (freqs[(size_t) i]);
            const float y = yForLevel (db[(size_t) i]);
            if (i == 0) p.startNewSubPath (x, y); else p.lineTo (x, y);
        }
        if (fill)
        {
            p.lineTo (plot.getRight(), plot.getBottom());
            p.lineTo (plot.getX(), plot.getBottom());
            p.closeSubPath();
        }
        return p;
    };
    auto& hub = proc.getAnalysis();
    if (analyzerView.pre && hub.hasSignal (VernierAudioProcessor::AnalysisHub::pre))
    {
        g.setColour (Theme::spectrumPre.withAlpha (0.55f));
        g.fillPath (spectrum (preDb, true));
    }
    if (analyzerView.post && hub.hasSignal (VernierAudioProcessor::AnalysisHub::post))
    {
        // post: a faint wash under a clear line, so it reads over the darker pre fill
        g.setColour (Theme::spectrumPost.withAlpha (0.12f));
        g.fillPath (spectrum (postDb, true));
        g.setColour (Theme::spectrumPost);
        g.strokePath (spectrum (postDb, false), juce::PathStrokeType (1.25f, juce::PathStrokeType::curved));
    }
    if (analyzerView.sidechain && proc.isSidechainConnected() && hub.hasSignal (VernierAudioProcessor::AnalysisHub::sidechain))
    {
        g.setColour (Theme::spectrumSc.withAlpha (0.8f));
        g.strokePath (spectrum (scDb, false), juce::PathStrokeType (1.0f));
    }
    // resonance markers: small downward triangles above the peaks
    if (analyzerView.resonances)
        for (int k = 0; k < numPeaks; ++k)
        {
            if (isCut (peaks[(size_t) k].freq)) continue;
            const float x = xForFreq (peaks[(size_t) k].freq), y = yForLevel (peaks[(size_t) k].db) - 9.0f;
            juce::Path t;
            t.addTriangle (x - 4.0f, y - 3.0f, x + 4.0f, y - 3.0f, x, y + 3.0f);
            g.setColour (Theme::lamp.withAlpha (mousePos.getDistanceFrom ({ x, y }) < 8.0f ? 1.0f : 0.7f));
            g.fillPath (t);
        }
}

void EqDisplay::drawCollisions (juce::Graphics& g)
{
    if (collisionSeverity.empty()) return;
    const int n = (int) collisionSeverity.size();
    for (int i = 0; i < n; ++i)
    {
        const float s = collisionSeverity[(size_t) i];
        if (s <= 0.02f) continue;
        const double f0 = vernier::dsp::binFrequency (std::max (0, i - 1)), f1 = vernier::dsp::binFrequency (std::min (n - 1, i + 1));
        const float x0 = xForFreq (std::sqrt (f0 * vernier::dsp::binFrequency (i))), x1 = xForFreq (std::sqrt (f1 * vernier::dsp::binFrequency (i)));
        const float h = plot.getHeight() * 0.22f * s;
        g.setColour (Theme::collision.withAlpha (0.18f + 0.3f * s));
        g.fillRect (juce::Rectangle<float> (x0, plot.getBottom() - h, juce::jmax (1.0f, x1 - x0), h));
    }
}

void EqDisplay::drawCurves (juce::Graphics& g)
{
    // each band's own curve, filled faintly in its colour
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto& band = bandsShown[(size_t) b];
        if (! band.used) continue;
        const auto colour = Theme::band (b);
        const bool sel = state.isSelected (b) || state.hovered == b;
        const float alpha = band.on ? 1.0f : 0.35f;
        const auto p = curvePath (bandDb[(size_t) b].data(), true);
        g.setColour (colour.withAlpha ((sel ? 0.20f : 0.08f) * alpha));
        g.fillPath (p);
        if (sel)
        {
            g.setColour (colour.withAlpha (0.8f * alpha));
            g.strokePath (curvePath (bandDb[(size_t) b].data(), false), juce::PathStrokeType (1.2f));
        }
        if (band.dynamic && band.on)
        {
            // the range the band can move through, and where it is now
            g.setColour (colour.withAlpha (0.9f));
            g.strokePath (curvePath (liveDb[(size_t) b].data(), false), juce::PathStrokeType (1.4f));
        }
    }
    // placement curves (stereo + each placement), dashed, then the main curve
    static const float dash[] = { 5.0f, 4.0f };
    for (int p = 1; p < 5; ++p)
    {
        if (! placeUsed[(size_t) p]) continue;
        std::array<float, kPoints> sum {};
        for (int i = 0; i < kPoints; ++i) sum[(size_t) i] = placeDb[0][(size_t) i] + placeDb[(size_t) p][(size_t) i];
        juce::Path dashed;
        juce::PathStrokeType (1.3f).createDashedStroke (dashed, curvePath (sum.data(), false), dash, 2);
        g.setColour (Theme::curve.withAlpha (0.65f));
        g.fillPath (dashed);
        // label at the right end
        g.setFont (Theme::caps (8.5f, 0.04f));
        g.drawText (placeShort ((Placement) p), juce::Rectangle<float> (plot.getRight() - 16.0f, yForGain (sum[kPoints - 40]) - 14.0f, 14.0f, 12.0f),
                    juce::Justification::centred, false);
    }
    g.setColour (Theme::curve);
    g.strokePath (curvePath (mainDb.data(), false), juce::PathStrokeType (2.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

    if (! previewDb.empty() && previewDb.size() == previewFreqs.size())
    {
        juce::Path p;
        for (size_t i = 0; i < previewDb.size(); ++i)
        {
            const float x = xForFreq (previewFreqs[i]), y = yForGain (previewDb[i]);
            if (i == 0) p.startNewSubPath (x, y); else p.lineTo (x, y);
        }
        static const float matchDash[] = { 6.0f, 4.0f };
        juce::Path dashed;
        juce::PathStrokeType (1.6f).createDashedStroke (dashed, p, matchDash, 2);
        g.setColour (Theme::lamp);
        g.fillPath (dashed);
    }
}

void EqDisplay::drawNodes (juce::Graphics& g)
{
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto& band = bandsShown[(size_t) b];
        if (! band.used) continue;
        const auto c = nodePosition (b);
        const auto colour = Theme::band (b);
        const bool sel = state.isSelected (b), hov = state.hovered == b;

        if (band.dynamic && gainNode (band.shape))
        {
            // dynamic range bar from the static gain to static + range, live marker on it
            const float y0 = yForGain (band.gain * gainScaleShown), y1 = yForGain ((band.gain + band.range) * gainScaleShown);
            const float yl = yForGain ((band.gain + liveOffset[(size_t) b]) * gainScaleShown);
            g.setColour (colour.withAlpha (0.5f));
            g.fillRect (juce::Rectangle<float> (c.x - 1.5f, juce::jmin (y0, y1), 3.0f, std::abs (y1 - y0)));
            g.setColour (colour);
            g.fillRect (juce::Rectangle<float> (c.x - 5.0f, yl - 1.0f, 10.0f, 2.0f));
        }

        const auto r = juce::Rectangle<float> (2.0f * kNodeR, 2.0f * kNodeR).withCentre (c);
        g.setColour (Theme::plotBg);
        g.fillEllipse (r.expanded (1.5f));
        g.setColour (band.on ? colour : colour.withAlpha (0.0f));
        g.fillEllipse (r);
        g.setColour (colour);
        g.drawEllipse (r, 1.5f);
        if (sel || hov)
        {
            g.setColour (sel ? Theme::text : Theme::textDim);
            g.drawEllipse (r.expanded (3.0f), 1.2f);
        }
        g.setFont (Theme::font (9.0f, true));
        g.setColour (band.on ? Theme::plotBg : colour);
        g.drawText (juce::String (b + 1), r.translated (0.0f, 0.5f), juce::Justification::centred, false);
        const auto ps = placeShort (band.place);
        if (ps.isNotEmpty())
        {
            g.setFont (Theme::caps (8.0f, 0.02f));
            g.setColour (colour);
            g.drawText (ps, juce::Rectangle<float> (c.x + kNodeR + 2.0f, c.y - kNodeR - 6.0f, 12.0f, 10.0f), juce::Justification::centredLeft, false);
        }
        if (proc.getSoloBand() == b)
        {
            g.setFont (Theme::caps (8.0f, 0.04f));
            g.setColour (Theme::lamp);
            g.drawText ("SOLO", juce::Rectangle<float> (c.x - 16.0f, c.y + kNodeR + 3.0f, 32.0f, 10.0f), juce::Justification::centred, false);
        }
    }
}

void EqDisplay::drawReadout (juce::Graphics& g)
{
    if (! mouseInside || ! plot.contains (mousePos)) return;
    juce::String text;
    const int node = drag == Drag::node && state.selected >= 0 ? state.selected : nodeAt (mousePos);
    if (node >= 0)
    {
        const auto& b = bandsShown[(size_t) node];
        text << juce::String (node + 1) << "  " << vparams::shapeNames()[(int) b.shape] << "  " << vparams::freqText (b.freq)
             << "  " << noteName (b.freq);
        if (gainNode (b.shape)) text << "  " << vparams::dbText (b.gain);
        if (vernier::dsp::usesQ (b.shape)) text << "  Q " << juce::String (b.q, b.q < 1.0f ? 2 : 1);
        if (b.dynamic) text << "  dyn " << vparams::dbText (liveOffset[(size_t) node]);
    }
    else
    {
        const double f = freqForX (mousePos.x);
        double eq = 0.0;
        currentCurve (&f, 1, &eq);
        text << vparams::freqText ((float) f) << "  " << noteName (f) << "   EQ " << vparams::dbText ((float) eq)
             << "   " << juce::String (levelForY (mousePos.y), 0) << " dBFS";
    }
    g.setFont (Theme::font (11.0f));
    const float w = juce::GlyphArrangement::getStringWidth (g.getCurrentFont(), text) + 16.0f;
    const auto r = juce::Rectangle<float> (plot.getX() + 8.0f, plot.getY() + 8.0f, w, 20.0f);
    g.setColour (Theme::bg0.withAlpha (0.85f));
    g.fillRoundedRectangle (r, 4.0f);
    g.setColour (Theme::text);
    g.drawText (text, r, juce::Justification::centred, false);
}

//==============================================================================
// interaction

void EqDisplay::mouseMove (const juce::MouseEvent& e)
{
    mousePos = e.position;
    mouseInside = true;
    const int h = nodeAt (e.position);
    if (h != state.hovered) { state.hovered = h; }
    setMouseCursor (sketchMode ? juce::MouseCursor::CrosshairCursor
                               : (h >= 0 || resonanceAt (e.position) >= 0 ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor));
    repaint();
}

void EqDisplay::mouseExit (const juce::MouseEvent&)
{
    mouseInside = false;
    state.hovered = -1;
    endRun();   // a run of wheel turns ends when the mouse leaves
    repaint();
}

void EqDisplay::focusLost (FocusChangeType)
{
    endRun();   // a run of arrow presses ends when the keys go elsewhere
}

void EqDisplay::mouseDown (const juce::MouseEvent& e)
{
    endRun();
    grabKeyboardFocus();
    mousePos = dragStart = e.position;
    drag = Drag::none;

    // the second press of a double-click on a resonance marker: the first press made the cut, this one must not
    // turn into a box selection (or the double-click into a band where the marker was)
    if (resonanceGrabbed && e.getNumberOfClicks() > 1) return;
    resonanceGrabbed = false;

    if (sketchMode && ! e.mods.isPopupMenu())
    {
        drag = Drag::sketch;
        sketchPoints.clear();
        sketchPoints.push_back (e.position);
        return;
    }

    const int node = nodeAt (e.position);
    if (node >= 0)
    {
        if (e.mods.isPopupMenu()) { if (! state.isSelected (node)) state.select (node); showBandMenu (node); return; }
        if (e.mods.isCommandDown())   // Ctrl / Cmd adds to or removes from the selection (Shift is for fine drags)
        {
            auto m = state.multi;
            if (state.isSelected (node)) m.erase (std::remove (m.begin(), m.end(), node), m.end()); else m.push_back (node);
            state.setMulti (m);
        }
        else if (! state.isSelected (node))
            state.select (node);
        else { state.selected = node; state.sendChangeMessage(); }

        model.beginEdit();
        startNodeDrag (e);
        return;
    }

    const int res = resonanceAt (e.position);
    if (res >= 0 && ! e.mods.isPopupMenu())
    {
        // spectrum grab: a click cuts the resonance, a click-and-drag places the new band where it is let go
        const auto& pk = peaks[(size_t) res];
        model.beginEdit();
        const int b = model.addBand (Shape::bell, (float) pk.freq, -juce::jlimit (3.0f, 12.0f, pk.prominenceDb * 0.75f),
                                     juce::jlimit (1.0f, 12.0f, pk.q));
        const auto name = "Cut resonance at " + vparams::freqText ((float) pk.freq);
        if (b < 0) { model.endEdit (name); return; }
        state.select (b);
        resonanceGrabbed = true;
        pendingEditName = name;
        startNodeDrag (e);
        return;
    }

    if (e.mods.isPopupMenu()) return;
    state.select (-1);
    drag = Drag::box;
    box = {};
}

/** Starts dragging the selected nodes, inside the undo step the caller has opened. The host gestures open as the
    drag moves each parameter (setDragged) and stay open until mouse up. */
void EqDisplay::startNodeDrag (const juce::MouseEvent& e)
{
    drag = Drag::node;
    dragQ = e.mods.isAltDown();
    dragFine = e.mods.isShiftDown();
    dragStartValues.clear();
    dragGestures.clear();
    for (int b : state.multi)
    {
        const auto band = model.get (b);
        dragStartValues.push_back ({ b, band.freq, band.gain, band.q });
    }
}

/** One write of a node drag. A parameter's host gesture begins with its first change and is held until mouse up:
    one gesture per parameter per drag, and only on what the drag moves (Touch / Latch automation overwrites a
    touched lane for as long as it is touched, so Q stays untouched under a frequency / gain drag). */
void EqDisplay::setDragged (int b, const char* id, float plain)
{
    auto* p = model.param (b, id);
    if (p == nullptr) return;
    const float v = juce::jlimit (0.0f, 1.0f, p->convertTo0to1 (plain));
    if (std::abs (v - p->getValue()) < 1.0e-7f) return;
    if (std::find (dragGestures.begin(), dragGestures.end(), p) == dragGestures.end())
    {
        p->beginChangeGesture();
        dragGestures.push_back (p);
    }
    p->setValueNotifyingHost (v);
}

void EqDisplay::endNodeDrag()
{
    // the gestures end while the undo step is still open (ParamUndo leaves them to the step), then the step closes
    for (auto* p : dragGestures) p->endChangeGesture();
    dragGestures.clear();
    if (pendingEditName.isNotEmpty())
        model.endEdit (std::exchange (pendingEditName, {}));
    else
        model.endEdit (dragStartValues.size() == 1 ? "Move band " + juce::String (dragStartValues.front().band + 1)
                                                   : "Move " + juce::String ((int) dragStartValues.size()) + " bands");
    drag = Drag::none;
}

void EqDisplay::mouseDrag (const juce::MouseEvent& e)
{
    const auto previous = std::exchange (mousePos, e.position);
    if (drag == Drag::sketch)
    {
        if (sketchPoints.empty() || std::abs (e.position.x - sketchPoints.back().x) >= 2.0f)
            sketchPoints.push_back (e.position);
        repaint();
        return;
    }
    if (drag == Drag::box)
    {
        box = juce::Rectangle<float> (dragStart, e.position);
        std::vector<int> inside;
        for (int b = 0; b < vparams::kNumBands; ++b)
            if (bandsShown[(size_t) b].used && box.contains (nodePosition (b))) inside.push_back (b);
        state.setMulti (inside);
        repaint();
        return;
    }
    if (drag != Drag::node) return;

    // Shift pressed or released mid-drag: go on at the new rate from where the nodes are (re-anchored at the last
    // position, so nothing jumps)
    const bool fine = e.mods.isShiftDown();
    if (fine != dragFine)
    {
        dragFine = fine;
        dragStart = previous;
        for (auto& s : dragStartValues)
        {
            const auto band = model.get (s.band);
            s.freq = band.freq;
            s.gain = band.gain;
            s.q = band.q;
        }
    }
    const auto d = (e.position - dragStart) * (fine ? 0.1f : 1.0f);
    const double octaves = (double) d.x / juce::jmax (1.0f, plot.getWidth()) * std::log2 (kMaxHz / kMinHz);
    // the node follows the mouse on the shown curve, where the gain scale applies (a negative one turns the gain
    // over); near 0 % the shown gain hardly moves, so the drag leaves the gain alone
    const bool moveGain = std::abs (gainScaleShown) >= 0.05;
    const double dGain = moveGain ? -(double) d.y / juce::jmax (1.0f, plot.getHeight() * 0.5f - 10.0f) * rangeDb / gainScaleShown : 0.0;
    for (const auto& s : dragStartValues)
    {
        const auto band = model.get (s.band);
        setDragged (s.band, ids::freq, juce::jlimit (10.0f, 30000.0f, (float) (s.freq * std::pow (2.0, octaves))));
        if (dragQ || ! gainNode (band.shape))
        {
            // vertical = Q (up = narrower / more resonant), 1 octave of travel per 80 units
            const double qf = std::pow (2.0, -(double) d.y / 80.0);
            if (vernier::dsp::usesQ (band.shape))
                setDragged (s.band, ids::q, juce::jlimit (0.025f, 40.0f, (float) (s.q * qf)));
        }
        else if (moveGain)
            setDragged (s.band, ids::gain, juce::jlimit (-30.0f, 30.0f, (float) (s.gain + dGain)));
    }
    updateCurves (false);
}

void EqDisplay::mouseUp (const juce::MouseEvent&)
{
    if (drag == Drag::node)
        endNodeDrag();
    else if (drag == Drag::sketch)
        applySketch();
    drag = Drag::none;
    box = {};
    repaint();
}

void EqDisplay::mouseDoubleClick (const juce::MouseEvent& e)
{
    if (sketchMode) return;
    // on a resonance marker, or the one the first click has just cut: the clicks were for the marker
    if (std::exchange (resonanceGrabbed, false) || resonanceAt (e.position) >= 0) return;
    const int node = nodeAt (e.position);
    if (node >= 0)
    {
        const auto band = model.get (node);
        model.set (node, ids::on, band.on ? 0.0f : 1.0f);
        return;
    }
    if (plot.contains (e.position)) addBandAt (e.position);
}

void EqDisplay::addBandAt (juce::Point<float> p)
{
    const double f = freqForX (p.x);
    Shape shape = Shape::bell;
    Slope slope = Slope::db12;
    if (f < 25.0) { shape = Shape::lowCut; slope = Slope::db24; }
    else if (f > 16000.0) { shape = Shape::highCut; slope = Slope::db24; }
    // the node lands under the mouse on the shown curve: its gain is the shown gain over the gain scale (flat near 0 %)
    const double gs = gainScaleShown;
    const float gain = std::abs (gs) < 0.05 ? 0.0f : juce::jlimit (-30.0f, 30.0f, (float) (gainForY (p.y) / gs));
    model.beginEdit();
    const int b = model.addBand (shape, (float) f, gain, shape == Shape::bell ? 1.0f : 0.7071f, slope);
    model.endEdit ("Add band");
    if (b >= 0) state.select (b);
}

void EqDisplay::mouseWheelMove (const juce::MouseEvent& e, const juce::MouseWheelDetails& w)
{
    // only over a node (on empty space it would change a band the mouse is not on), and not mid-drag (the drag
    // holds the gestures and the undo step)
    const int b = nodeAt (e.position);
    if (b < 0 || drag != Drag::none) return;
    const auto band = model.get (b);
    if (! vernier::dsp::usesQ (band.shape)) return;
    const float delta = (std::abs (w.deltaX) > std::abs (w.deltaY) ? -w.deltaX : w.deltaY) * (w.isReversed ? -1.0f : 1.0f);
    const float factor = std::pow (2.0f, delta * (e.mods.isShiftDown() ? 0.15f : 1.0f));
    model.beginEdit();
    model.set (b, ids::q, juce::jlimit (0.025f, 40.0f, band.q * factor));
    endRunEdit ("Change " + model.param (b, ids::q)->getName (32));
}

void EqDisplay::nudgeSelected (double freqFactor, double gainDelta)
{
    if (state.multi.empty() || drag != Drag::none) return;   // (not mid-drag: the drag holds the gestures and the undo step)
    // Up moves the node up on the display: with a negative gain scale that is a lower gain
    if (gainScaleShown < 0.0) gainDelta = -gainDelta;
    model.beginEdit();
    for (int b : state.multi)
    {
        const auto band = model.get (b);
        model.set (b, ids::freq, juce::jlimit (10.0f, 30000.0f, (float) (band.freq * freqFactor)));
        if (gainNode (band.shape)) model.set (b, ids::gain, juce::jlimit (-30.0f, 30.0f, (float) (band.gain + gainDelta)));
    }
    endRunEdit (state.multi.size() > 1 ? "Nudge " + juce::String ((int) state.multi.size()) + " bands"
                                       : "Nudge band " + juce::String (state.selected + 1));
}

/** Ends the edit of one wheel turn or arrow press (opened with beginEdit). A quick run of them is one undo step,
    `name`: each is recorded at once and continues the run's step, the same edit again within ~400 ms with nothing
    else done here (a click, another key, the mouse leaving, the focus going) in between. No step is held open
    between two of them, so an edit made elsewhere meanwhile (a knob, the table) stays a step of its own, and the
    run goes on as a new step after it (ParamUndo::endCompound). */
void EqDisplay::endRunEdit (const juce::String& name)
{
    model.endEdit (name, name == runName);
    runName = name;
    startTimer (400);
}

void EqDisplay::endRun()
{
    stopTimer();
    runName = {};
}

bool EqDisplay::keyPressed (const juce::KeyPress& key)
{
    const bool fine = key.getModifiers().isShiftDown();
    const int code = key.getKeyCode();
    if (code == juce::KeyPress::leftKey)  { nudgeSelected (std::pow (2.0, -(fine ? 1.0 / 48.0 : 1.0 / 12.0)), 0.0); return true; }
    if (code == juce::KeyPress::rightKey) { nudgeSelected (std::pow (2.0, fine ? 1.0 / 48.0 : 1.0 / 12.0), 0.0); return true; }
    if (code == juce::KeyPress::upKey)    { nudgeSelected (1.0, fine ? 0.1 : 0.5); return true; }
    if (code == juce::KeyPress::downKey)  { nudgeSelected (1.0, fine ? -0.1 : -0.5); return true; }
    endRun();   // any other key ends a run of arrow presses
    if (code == juce::KeyPress::deleteKey || code == juce::KeyPress::backspaceKey) { deleteSelected(); return true; }
    if (code == juce::KeyPress::escapeKey) { state.select (-1); if (sketchMode) setSketchMode (false); return true; }
    if (key.getTextCharacter() == 's' || key.getTextCharacter() == 'S')
    {
        if (state.selected >= 0) proc.setSoloBand (proc.getSoloBand() == state.selected ? -1 : state.selected);
        repaint();
        return true;
    }
    if (key == juce::KeyPress ('a', juce::ModifierKeys::commandModifier, 0))
    {
        std::vector<int> all;
        for (int b = 0; b < vparams::kNumBands; ++b) if (bandsShown[(size_t) b].used) all.push_back (b);
        state.setMulti (all);
        return true;
    }
    return false;
}

void EqDisplay::deleteSelected()
{
    if (state.multi.empty()) return;
    model.beginEdit();
    for (int b : state.multi) model.resetBand (b);
    model.endEdit (state.multi.size() > 1 ? "Delete bands" : "Delete band " + juce::String (state.selected + 1));
    state.select (-1);   // (a solo on a deleted band ended with it: BandModel::resetBand)
}

void EqDisplay::showBandMenu (int b)
{
    const auto band = model.get (b);
    juce::PopupMenu shapes, slopes, places, m;
    for (int i = 0; i < vparams::shapeNames().size(); ++i)
        shapes.addItem (100 + i, vparams::shapeNames()[i], true, (int) band.shape == i);
    for (int i = 0; i < vparams::slopeNames().size(); ++i)
        slopes.addItem (200 + i, vparams::slopeNames()[i], vernier::dsp::usesSlope (band.shape), (int) band.slope == i);
    for (int i = 0; i < vparams::placeNames().size(); ++i)
        places.addItem (300 + i, vparams::placeNames()[i], true, (int) band.place == i);
    m.addSectionHeader ("Band " + juce::String (b + 1));
    m.addSubMenu ("Shape", shapes);
    m.addSubMenu ("Slope", slopes, vernier::dsp::usesSlope (band.shape));
    m.addSubMenu ("Placement", places);
    m.addSeparator();
    m.addItem (1, "Enabled", true, band.on);
    m.addItem (2, "Dynamic", true, band.dynamic);
    m.addItem (3, "Solo", true, proc.getSoloBand() == b);
    m.addItem (4, "Invert gain", gainNode (band.shape));
    m.addSeparator();
    m.addItem (5, state.multi.size() > 1 ? "Delete selected bands" : "Delete band");
    m.setLookAndFeel (&getLookAndFeel());

    // at the node: the mouse position mapped through the scaled canvas to the screen, and the display as the
    // target so the menu takes the editor's scale
    const auto at = localAreaToGlobal (juce::Rectangle<int> (juce::roundToInt (mousePos.x), juce::roundToInt (mousePos.y), 1, 1));
    juce::Component::SafePointer<EqDisplay> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (this).withTargetScreenArea (at),
                     [safe, b, band] (int r)
    {
        if (safe == nullptr || r == 0) return;
        auto& md = safe->model;
        if (r >= 100 && r < 200) md.set (b, ids::shape, (float) (r - 100));
        else if (r >= 200 && r < 300) md.set (b, ids::slope, (float) (r - 200));
        else if (r >= 300 && r < 400) md.set (b, ids::place, (float) (r - 300));
        else if (r == 1) md.set (b, ids::on, band.on ? 0.0f : 1.0f);
        else if (r == 2) md.set (b, ids::dyn, band.dynamic ? 0.0f : 1.0f);
        else if (r == 3) safe->proc.setSoloBand (safe->proc.getSoloBand() == b ? -1 : b);
        else if (r == 4) md.set (b, ids::gain, -band.gain);
        else if (r == 5) safe->deleteSelected();
        safe->repaint();
    });
}

void EqDisplay::setSketchMode (bool on)
{
    sketchMode = on;
    // a stroke in progress (Escape mid-stroke) is dropped: the mouse up that follows must not apply it
    sketchPoints.clear();
    if (drag == Drag::sketch) drag = Drag::none;
    setMouseCursor (on ? juce::MouseCursor::CrosshairCursor : juce::MouseCursor::NormalCursor);
    repaint();
    if (onSketchModeChanged) onSketchModeChanged (on);
}

void EqDisplay::applySketch()
{
    // The fit replaces the enabled static stereo bands only: the L / R / M / S, dynamic and disabled bands stay,
    // so the target is what the replaced bands must add to the kept ones. The display shows gains times the gain
    // scale, so the fitted gains are the shown target over it (and near 0 % there is nothing to fit).
    const double gs = gainScaleShown;
    if (sketchPoints.size() < 3 || std::abs (gs) < 0.05) { sketchPoints.clear(); return; }
    std::sort (sketchPoints.begin(), sketchPoints.end(), [] (auto a, auto b) { return a.x < b.x; });
    updateCurves (false);   // the bands as they are now (the target is built from them)

    // the target: the current curve, with the drawn stretch replacing it
    constexpr int n = 256;
    std::array<double, n> f {}, target {};
    for (int i = 0; i < n; ++i) f[(size_t) i] = 20.0 * std::pow (1000.0, (double) i / (n - 1));
    currentCurve (f.data(), n, target.data());
    const float x0 = sketchPoints.front().x, x1 = sketchPoints.back().x;
    for (int i = 0; i < n; ++i)
    {
        const float x = xForFreq (f[(size_t) i]);
        if (x < x0 || x > x1) continue;
        auto it = std::lower_bound (sketchPoints.begin(), sketchPoints.end(), x, [] (auto p, float v) { return p.x < v; });
        const auto hi = it == sketchPoints.end() ? sketchPoints.back() : *it;
        const auto lo = it == sketchPoints.begin() ? sketchPoints.front() : *(it - 1);
        const float t = hi.x > lo.x ? (x - lo.x) / (hi.x - lo.x) : 0.0f;
        target[(size_t) i] = gainForY (lo.y + (hi.y - lo.y) * t);
    }

    auto replaced = [] (const BandModel::Band& band) { return band.used && band.on && ! band.dynamic && band.place == Placement::stereo; };
    int slots = 0;   // for the fitted bands: the free ones and the replaced ones
    for (int b = 0; b < vparams::kNumBands; ++b)
    {
        const auto& band = bandsShown[(size_t) b];
        if (! band.used || replaced (band)) { ++slots; continue; }
        // a kept band in the stereo sum (a dynamic one, at its live gain as the sum has it): not the fit's to make
        if (band.on && band.place == Placement::stereo)
            for (int i = 0; i < n; ++i) target[(size_t) i] -= curveAt (liveDb[(size_t) b].data(), f[(size_t) i]);
    }
    for (auto& t : target) t /= gs;

    vernier::dsp::FitOptions opt;
    opt.maxBands = std::min (12, slots);   // no more than there is room for
    opt.maxGainDb = 24.0;
    std::array<vernier::dsp::BandSpec, 24> fitted {};
    const int count = vernier::dsp::fitCurve (f.data(), target.data(), n, proc.getSampleRateForUi(), opt, fitted.data());
    sketchPoints.clear();
    if (count == 0) return;   // nothing fitted (or no room): the bands stay as they are

    model.beginEdit();
    for (int b = 0; b < vparams::kNumBands; ++b)
        if (replaced (bandsShown[(size_t) b])) model.resetBand (b);
    for (int k = 0; k < count; ++k)
        model.addBand (fitted[(size_t) k].shape, (float) fitted[(size_t) k].freq, (float) fitted[(size_t) k].gainDb,
                       (float) fitted[(size_t) k].q, fitted[(size_t) k].slope);
    model.endEdit ("Sketch");
    state.select (-1);
    if (onSketchApplied) onSketchApplied();
}

juce::String EqDisplay::getTooltip()
{
    if (sketchMode) return "Sketch: draw the curve you want; VERNIER fits bands to it when you let go. Escape leaves sketch mode.";
    const int res = resonanceAt (mousePos);
    if (res >= 0)
        return "Resonance at " + vparams::freqText ((float) peaks[(size_t) res].freq) + ", " + juce::String (peaks[(size_t) res].prominenceDb, 1)
             + " dB above its surroundings. Click to add a cut there, or drag to place it.";
    if (meterBounds().expanded (3.0f, 0.0f).contains (mousePos))
        return "Output peak (L / R), on the analyser's dBFS scale. The tick holds the last peak for 1.5 s.";
    if (nodeAt (mousePos) >= 0)
        return "Drag to move (Shift: fine, Alt: Q). Wheel: Q. Double-click: on / off. Right-click: shape, slope, placement, dynamic, solo.";
    return "Double-click to add a band. Drag across empty space to select several bands.";
}
