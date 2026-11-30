#include "Controls.h"
#include "../UndoStep.h"

//==============================================================================
ArcKnob::ArcKnob (juce::AudioProcessorValueTreeState& state, const juce::String& paramId,
                  const juce::String& captionText, const juce::String& description, juce::Colour valueColour)
    : apvts (state), caption (captionText)
{
    param = dynamic_cast<juce::RangedAudioParameter*> (state.getParameter (paramId));
    jassert (param != nullptr);

    slider.setSliderStyle (juce::Slider::RotaryVerticalDrag);
    slider.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
    slider.setRotaryParameters (juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
    slider.setMouseDragSensitivity (200);
    slider.setVelocityBasedMode (false);
    slider.setScrollWheelEnabled (true);
    slider.setColour (juce::Slider::rotarySliderFillColourId, valueColour);
    slider.setWantsKeyboardFocus (true);
    slider.setTitle (caption);
    slider.setHelpText (description);
    slider.setTooltip (caption + "\n" + description);
    addAndMakeVisible (slider);

    attachment = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (state, paramId, slider);
    // double-click returns to the parameter default
    slider.setDoubleClickReturnValue (true, param->convertFrom0to1 (param->getDefaultValue()));
    slider.addListener (this);

    value.setFont (theme::mono (12.0f));
    value.setColour (juce::Label::textColourId, theme::text);
    value.setJustificationType (juce::Justification::centred);
    value.setEditable (false, true, false);
    value.setTooltip ("Click to type a value");
    value.onTextChange = [this]
    {
        if (param == nullptr) return;
        const float v = juce::jlimit (0.0f, 1.0f, param->getValueForText (value.getText()));
        // A typed value is a user action of its own: one undo step, never merged into the last drag
        performAsUndoStep (apvts, "Set " + caption, [this, v]
        {
            param->beginChangeGesture();
            param->setValueNotifyingHost (v);
            param->endChangeGesture();
        });
        updateValueText();
    };
    addAndMakeVisible (value);

    setTitle (caption);
    setDescription (description);
    updateValueText();
}

ArcKnob::~ArcKnob()
{
    slider.removeListener (this);
}

void ArcKnob::setBipolar (bool b)
{
    slider.getProperties().set ("bipolar", b);
    slider.repaint();
}

void ArcKnob::setDimmed (bool shouldDim)
{
    if (dimmed == shouldDim) return;
    dimmed = shouldDim;
    slider.setAlpha (dimmed ? 0.4f : 1.0f);
    value.setAlpha (dimmed ? 0.4f : 1.0f);
    repaint();
}

void ArcKnob::sliderValueChanged (juce::Slider*)
{
    updateValueText();
}

void ArcKnob::updateValueText()
{
    if (param != nullptr)
        value.setText (param->getCurrentValueAsText(), juce::dontSendNotification);
}

void ArcKnob::paint (juce::Graphics& g)
{
    g.setColour (dimmed ? theme::textFaint : theme::textDim);
    g.setFont (theme::ui (11.0f));
    g.drawFittedText (caption, getLocalBounds().removeFromTop (kCaptionHeight), juce::Justification::centred, 1);
}

void ArcKnob::resized()
{
    auto r = getLocalBounds();
    r.removeFromTop (kCaptionHeight);
    value.setBounds (r.removeFromBottom (kValueHeight));
    slider.setBounds (r);
}

//==============================================================================
Segmented::Segmented (juce::AudioProcessorValueTreeState& state, const juce::String& paramId,
                      const juce::StringArray& segmentLabels, const juce::String& description)
    : labels (segmentLabels)
{
    param = dynamic_cast<juce::RangedAudioParameter*> (state.getParameter (paramId));
    jassert (param != nullptr);

    attachment = std::make_unique<juce::ParameterAttachment> (*param,
        [this] (float v)
        {
            selected = juce::jlimit (0, labels.size() - 1, juce::roundToInt (v));
            repaint();
        },
        state.undoManager);
    attachment->sendInitialUpdate();

    setWantsKeyboardFocus (true);
    setTitle (param->getName (64));
    setDescription (description);
    setTooltip (param->getName (64) + "\n" + description);
    setRepaintsOnMouseActivity (true);
}

Segmented::~Segmented() = default;

int Segmented::segmentAt (juce::Point<int> p) const
{
    if (labels.isEmpty()) return -1;
    const float w = (float) getWidth() / (float) labels.size();
    return juce::jlimit (0, labels.size() - 1, (int) ((float) p.x / w));
}

void Segmented::choose (int index)
{
    if (index < 0 || index >= labels.size() || attachment == nullptr) return;
    attachment->setValueAsCompleteGesture ((float) index);
}

void Segmented::mouseDown (const juce::MouseEvent& e)  { if (isEnabled()) choose (segmentAt (e.getPosition())); }
void Segmented::mouseMove (const juce::MouseEvent& e)  { const int h = segmentAt (e.getPosition()); if (h != hover) { hover = h; repaint(); } }
void Segmented::mouseExit (const juce::MouseEvent&)    { hover = -1; repaint(); }

bool Segmented::keyPressed (const juce::KeyPress& k)
{
    if (k.isKeyCode (juce::KeyPress::leftKey))  { choose (juce::jmax (0, selected - 1)); return true; }
    if (k.isKeyCode (juce::KeyPress::rightKey)) { choose (juce::jmin (labels.size() - 1, selected + 1)); return true; }
    return false;
}

void Segmented::resized() {}

void Segmented::paint (juce::Graphics& g)
{
    auto r = getLocalBounds().toFloat().reduced (0.5f);
    const float corner = juce::jmin (5.0f, r.getHeight() * 0.3f);
    g.setColour (theme::raised);
    g.fillRoundedRectangle (r, corner);

    const int n = labels.size();
    const float w = r.getWidth() / (float) juce::jmax (1, n);
    g.setFont (theme::ui (juce::jmin (12.0f, r.getHeight() * 0.48f), true));

    for (int i = 0; i < n; ++i)
    {
        auto seg = juce::Rectangle<float> (r.getX() + w * (float) i, r.getY(), w, r.getHeight());
        const bool on = i == selected;
        if (on)
        {
            g.setColour (accent.withAlpha (isEnabled() ? 1.0f : 0.4f));
            g.fillRoundedRectangle (seg.reduced (2.0f), corner - 1.0f);
        }
        else if (i == hover && isEnabled())
        {
            g.setColour (theme::text.withAlpha (0.06f));
            g.fillRoundedRectangle (seg.reduced (2.0f), corner - 1.0f);
        }

        g.setColour (on ? theme::plotBg : (isEnabled() ? theme::text : theme::textFaint));
        g.drawFittedText (labels[i], seg.toNearestInt().reduced (3, 0), juce::Justification::centred, 1);

        if (i > 0 && ! on && i - 1 != selected)
        {
            g.setColour (theme::hairline);
            g.drawVerticalLine ((int) seg.getX(), seg.getY() + 6.0f, seg.getBottom() - 6.0f);
        }
    }

    g.setColour (hasKeyboardFocus (false) ? theme::amber.withAlpha (0.7f) : theme::hairline);
    g.drawRoundedRectangle (r, corner, 1.0f);
}

std::unique_ptr<juce::AccessibilityHandler> Segmented::createAccessibilityHandler()
{
    struct ValueIface final : juce::AccessibilityTextValueInterface
    {
        explicit ValueIface (Segmented& s) : owner (s) {}
        bool isReadOnly() const override { return false; }
        juce::String getCurrentValueAsString() const override { return owner.labels[owner.selected]; }
        void setValueAsString (const juce::String& v) override { owner.choose (owner.labels.indexOf (v)); }
        Segmented& owner;
    };

    return std::make_unique<juce::AccessibilityHandler> (*this, juce::AccessibilityRole::comboBox,
        juce::AccessibilityActions().addAction (juce::AccessibilityActionType::press, [this] { choose ((selected + 1) % juce::jmax (1, labels.size())); }),
        juce::AccessibilityHandler::Interfaces { std::make_unique<ValueIface> (*this) });
}
