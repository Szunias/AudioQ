#pragma once

#include <JuceHeader.h>

/**
 * MyLookAndFeel
 *
 * A studio-grade LookAndFeel for AudioQ.
 * The styling avoids "dashboard" visuals and instead emphasizes
 * restrained contrast, a single amber accent, and precision controls.
 */
class MyLookAndFeel : public juce::LookAndFeel_V4
{
public:
    //==========================================================================
    // Color palette constants
    //==========================================================================
    static inline const juce::Colour kBackgroundDeep   { 0xFF090B0F };
    static inline const juce::Colour kBackgroundMid    { 0xFF11161D };
    static inline const juce::Colour kBackgroundTop    { 0xFF1A232D };
    static inline const juce::Colour kPanelBg          { 0xFF151A21 };
    static inline const juce::Colour kPanelBgRaised    { 0xFF1B222B };
    static inline const juce::Colour kPanelBorder      { 0xFF313A44 };
    static inline const juce::Colour kPanelHairline    { 0xFF58626D };
    static inline const juce::Colour kAccentAmber      { 0xFFFFB347 };
    static inline const juce::Colour kAccentAmberSoft  { 0xFFEE8F1D };
    static inline const juce::Colour kAccentMuted      { 0xFF9E6A1C };
    static inline const juce::Colour kKnobBody         { 0xFF242B34 };
    static inline const juce::Colour kKnobBodyLight    { 0xFF303844 };
    static inline const juce::Colour kKnobTrack        { 0xFF424B57 };
    static inline const juce::Colour kTextPrimary      { 0xFFF5F1E8 };
    static inline const juce::Colour kTextSecondary    { 0xFF9EA7B0 };
    static inline const juce::Colour kTextMuted        { 0xFF6D7680 };
    static inline const juce::Colour kDanger           { 0xFFFF615A };
    static inline const juce::Colour kHeaderBg         { 0xFF0E1319 };

    //==========================================================================
    MyLookAndFeel()
    {
        // Slider colors
        setColour(juce::Slider::thumbColourId,                 kAccentAmber);
        setColour(juce::Slider::rotarySliderFillColourId,      kKnobTrack);
        setColour(juce::Slider::rotarySliderOutlineColourId,   kPanelBorder);
        setColour(juce::Slider::textBoxTextColourId,           kTextPrimary);
        setColour(juce::Slider::textBoxOutlineColourId,        kPanelBorder);
        setColour(juce::Slider::textBoxBackgroundColourId,     kPanelBgRaised);

        // ComboBox colors
        setColour(juce::ComboBox::backgroundColourId,  kPanelBgRaised);
        setColour(juce::ComboBox::textColourId,        kTextPrimary);
        setColour(juce::ComboBox::outlineColourId,     kPanelBorder);

        // TextButton colors
        setColour(juce::TextButton::buttonColourId,    kPanelBgRaised);
        setColour(juce::TextButton::buttonOnColourId,  kAccentAmberSoft);
        setColour(juce::TextButton::textColourOnId,    juce::Colour(0xFF101317));
        setColour(juce::TextButton::textColourOffId,   kTextPrimary);

        // Label colors
        setColour(juce::Label::textColourId,           kTextSecondary);

        // PopupMenu colors (for ComboBox dropdowns)
        setColour(juce::PopupMenu::backgroundColourId,            kPanelBgRaised);
        setColour(juce::PopupMenu::textColourId,                  kTextPrimary);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, kAccentAmber.withAlpha(0.18f));
        setColour(juce::PopupMenu::highlightedTextColourId,       kTextPrimary);
    }

    //==========================================================================
    // Editor background
    //==========================================================================

    /**
     * Draws a smooth vertical gradient background for the plugin editor.
     * Transitions from kBackgroundMid at the top to kBackgroundDeep at the bottom.
     */
    void drawEditorBackground(juce::Graphics& g, int width, int height)
    {
        juce::ColourGradient backgroundGrad(kBackgroundTop, (float)width * 0.5f, 0.0f,
                                            kBackgroundDeep, (float)width * 0.5f, (float)height,
                                            false);
        backgroundGrad.addColour(0.35, kBackgroundMid);
        g.setGradientFill(backgroundGrad);
        g.fillAll();

        juce::ColourGradient topGlow(kAccentAmber.withAlpha(0.10f),
                                     (float)width * 0.5f, (float)height * 0.08f,
                                     juce::Colours::transparentBlack,
                                     (float)width * 0.5f, (float)height * 0.55f,
                                     true);
        g.setGradientFill(topGlow);
        g.fillEllipse((float)width * 0.18f, -(float)height * 0.12f,
                      (float)width * 0.64f, (float)height * 0.52f);

        g.setColour(juce::Colours::black.withAlpha(0.16f));
        g.drawRect(0, 0, width, height, 1);
    }

    //==========================================================================
    // Rotary Slider -- premium arc style knob with shadow, glow, concavity
    //==========================================================================

    void drawRotarySlider(juce::Graphics& g,
                          int x, int y,
                          int width, int height,
                          float sliderPos,
                          float rotaryStartAngle,
                          float rotaryEndAngle,
                          juce::Slider& /*slider*/) override
    {
        // 1. Calculate geometry
        auto bounds = juce::Rectangle<int>(x, y, width, height).toFloat().reduced(4.0f);
        float centreX = bounds.getCentreX();
        float centreY = bounds.getCentreY();
        float radius  = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;

        float arcRadius = radius - 3.0f;
        float knobRadius = arcRadius * 0.64f;

        float currentAngle = rotaryStartAngle + sliderPos * (rotaryEndAngle - rotaryStartAngle);

        // 2. Drop shadow beneath knob body
        {
            juce::ColourGradient shadowGrad(juce::Colours::black.withAlpha(0.45f),
                                            centreX, centreY + knobRadius * 0.3f,
                                            juce::Colours::transparentBlack,
                                            centreX, centreY + knobRadius * 1.6f,
                                            true);
            g.setGradientFill(shadowGrad);
            g.fillEllipse(centreX - knobRadius * 1.15f, centreY - knobRadius * 0.85f,
                          knobRadius * 2.3f, knobRadius * 2.5f);
        }

        // 3. Draw BACKGROUND ARC (full range track) -- softer, slightly thicker
        {
            juce::Path bgArc;
            bgArc.addArc(centreX - arcRadius, centreY - arcRadius,
                         arcRadius * 2.0f, arcRadius * 2.0f,
                         rotaryStartAngle, rotaryEndAngle,
                         true);

            g.setColour(kKnobTrack.withAlpha(0.50f));
            g.strokePath(bgArc, juce::PathStrokeType(3.0f,
                         juce::PathStrokeType::curved,
                         juce::PathStrokeType::rounded));
        }

        // 4. Draw VALUE ARC with glow
        if (sliderPos > 0.0f)
        {
            juce::Path valueArc;
            valueArc.addArc(centreX - arcRadius, centreY - arcRadius,
                            arcRadius * 2.0f, arcRadius * 2.0f,
                            rotaryStartAngle, currentAngle,
                            true);

            float startX = centreX + arcRadius * std::cos(rotaryStartAngle - juce::MathConstants<float>::halfPi);
            float startY = centreY + arcRadius * std::sin(rotaryStartAngle - juce::MathConstants<float>::halfPi);
            float endX   = centreX + arcRadius * std::cos(currentAngle - juce::MathConstants<float>::halfPi);
            float endY   = centreY + arcRadius * std::sin(currentAngle - juce::MathConstants<float>::halfPi);

            // Subtle translucent glow stroke behind solid arc
            {
                juce::ColourGradient glowGrad(kAccentAmber.withAlpha(0.14f), startX, startY,
                                              kAccentAmberSoft.withAlpha(0.08f), endX, endY,
                                              false);
                g.setGradientFill(glowGrad);
                g.strokePath(valueArc, juce::PathStrokeType(5.0f,
                             juce::PathStrokeType::curved,
                             juce::PathStrokeType::rounded));
            }

            // Solid value arc
            {
                juce::ColourGradient arcGrad(kAccentAmber, startX, startY,
                                             kAccentAmberSoft, endX, endY,
                                             false);
                g.setGradientFill(arcGrad);
                g.strokePath(valueArc, juce::PathStrokeType(3.0f,
                             juce::PathStrokeType::curved,
                             juce::PathStrokeType::rounded));
            }
        }

        // 5. Draw KNOB BODY -- two-layer gradient for concavity illusion
        {
            // Dark base layer
            juce::ColourGradient baseGrad(kKnobBody.darker(0.3f), centreX, centreY + knobRadius * 0.5f,
                                          kKnobBody, centreX, centreY - knobRadius * 0.5f,
                                          true);
            g.setGradientFill(baseGrad);
            g.fillEllipse(centreX - knobRadius, centreY - knobRadius,
                          knobRadius * 2.0f, knobRadius * 2.0f);

            // Offset highlight layer (top-left lit)
            juce::ColourGradient highlightGrad(kKnobBodyLight.withAlpha(0.7f),
                                               centreX - knobRadius * 0.35f,
                                               centreY - knobRadius * 0.35f,
                                               juce::Colours::transparentBlack,
                                               centreX + knobRadius * 0.5f,
                                               centreY + knobRadius * 0.5f,
                                               true);
            g.setGradientFill(highlightGrad);
            g.fillEllipse(centreX - knobRadius, centreY - knobRadius,
                          knobRadius * 2.0f, knobRadius * 2.0f);
        }

        // 6. Subtle border ring on the knob
        {
            g.setColour(kPanelHairline.withAlpha(0.45f));
            g.drawEllipse(centreX - knobRadius, centreY - knobRadius,
                          knobRadius * 2.0f, knobRadius * 2.0f, 1.0f);
        }

        // 7. Dot pointer on the knob face (replacing rectangular pointer)
        {
            float dotDist = knobRadius * 0.55f;
            float dotR = 2.8f;
            float dotPosX = centreX + dotDist * std::cos(currentAngle - juce::MathConstants<float>::halfPi);
            float dotPosY = centreY + dotDist * std::sin(currentAngle - juce::MathConstants<float>::halfPi);

            g.setColour(kTextPrimary.withAlpha(0.95f));
            g.fillEllipse(dotPosX - dotR, dotPosY - dotR, dotR * 2.0f, dotR * 2.0f);
        }

        // 8. Draw enlarged INDICATOR DOT at current value position on the arc + glow ring
        {
            float dotAngle = currentAngle;
            float dotRadius = 3.5f;

            float dotX = centreX + arcRadius * std::cos(dotAngle - juce::MathConstants<float>::halfPi);
            float dotY = centreY + arcRadius * std::sin(dotAngle - juce::MathConstants<float>::halfPi);

            // Glow ring behind the dot
            g.setColour(kAccentAmber.withAlpha(0.25f));
            g.fillEllipse(dotX - dotRadius * 2.2f, dotY - dotRadius * 2.2f,
                          dotRadius * 4.4f, dotRadius * 4.4f);

            g.setColour(kAccentAmber);
            g.fillEllipse(dotX - dotRadius, dotY - dotRadius,
                          dotRadius * 2.0f, dotRadius * 2.0f);
        }
    }

    //==========================================================================
    // Slider TextBox -- refined styling
    //==========================================================================

    juce::Label* createSliderTextBox(juce::Slider& slider) override
    {
        auto* label = LookAndFeel_V4::createSliderTextBox(slider);
        label->setFont(juce::Font(11.0f, juce::Font::plain));
        label->setColour(juce::Label::backgroundColourId, kPanelBg);
        label->setColour(juce::Label::outlineColourId, kPanelBorder.withAlpha(0.6f));
        label->setColour(juce::Label::textColourId, kTextPrimary);
        label->setJustificationType(juce::Justification::centred);
        return label;
    }

    //==========================================================================
    // Button Background -- gradient fills with glow states
    //==========================================================================

    void drawButtonBackground(juce::Graphics& g,
                              juce::Button& button,
                              const juce::Colour& /*backgroundColour*/,
                              bool isMouseOverButton,
                              bool isButtonDown) override
    {
        auto bounds = button.getLocalBounds().toFloat().reduced(1.0f);
        const float cornerRadius = 7.0f;

        bool isToggled = button.getToggleState();

        if (isToggled)
        {
            // Vertical gradient fill for toggled state
            juce::ColourGradient toggleGrad(kAccentAmber, bounds.getCentreX(), bounds.getY(),
                                            kAccentAmberSoft, bounds.getCentreX(), bounds.getBottom(),
                                            false);
            g.setGradientFill(toggleGrad);
            g.fillRoundedRectangle(bounds, cornerRadius);

            // Inner shadow band at top
            juce::ColourGradient innerShadow(juce::Colours::black.withAlpha(0.18f),
                                             bounds.getCentreX(), bounds.getY(),
                                             juce::Colours::transparentBlack,
                                             bounds.getCentreX(), bounds.getY() + 6.0f,
                                             false);
            g.setGradientFill(innerShadow);
            g.fillRoundedRectangle(bounds, cornerRadius);

            g.setColour(kAccentAmberSoft.brighter(0.2f));
            g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);
        }
        else if (isButtonDown)
        {
            juce::ColourGradient pressGrad(kPanelBgRaised.brighter(0.12f), bounds.getCentreX(), bounds.getY(),
                                           kPanelBgRaised.brighter(0.04f), bounds.getCentreX(), bounds.getBottom(),
                                           false);
            g.setGradientFill(pressGrad);
            g.fillRoundedRectangle(bounds, cornerRadius);

            g.setColour(kAccentAmber.withAlpha(0.9f));
            g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);
        }
        else if (isMouseOverButton)
        {
            juce::ColourGradient hoverGrad(kPanelBgRaised.brighter(0.06f), bounds.getCentreX(), bounds.getY(),
                                           kPanelBgRaised, bounds.getCentreX(), bounds.getBottom(),
                                           false);
            g.setGradientFill(hoverGrad);
            g.fillRoundedRectangle(bounds, cornerRadius);

            // Amber border glow on hover
            g.setColour(kAccentAmber.withAlpha(0.45f));
            g.drawRoundedRectangle(bounds.reduced(0.5f), cornerRadius, 1.5f);
            g.setColour(kPanelHairline.withAlpha(0.65f));
            g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);
        }
        else
        {
            juce::ColourGradient defaultGrad(kPanelBgRaised.brighter(0.02f), bounds.getCentreX(), bounds.getY(),
                                             kPanelBgRaised.darker(0.02f), bounds.getCentreX(), bounds.getBottom(),
                                             false);
            g.setGradientFill(defaultGrad);
            g.fillRoundedRectangle(bounds, cornerRadius);

            g.setColour(kPanelBorder);
            g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);
        }
    }

    //==========================================================================
    // ComboBox
    //==========================================================================

    void drawComboBox(juce::Graphics& g,
                      int width, int height,
                      bool /*isButtonDown*/,
                      int, int, int, int,
                      juce::ComboBox& /*box*/) override
    {
        auto bounds = juce::Rectangle<float>(0.0f, 0.0f, (float)width, (float)height);
        const float cornerRadius = 6.0f;

        // Background
        g.setColour(kPanelBgRaised);
        g.fillRoundedRectangle(bounds, cornerRadius);

        // Border
        g.setColour(kPanelBorder);
        g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);

        // Down-arrow in amber
        float arrowX = (float)width - 15.0f;
        float arrowY = (float)height * 0.5f;

        juce::Path arrow;
        arrow.startNewSubPath(arrowX - 5.0f, arrowY - 3.0f);
        arrow.lineTo(arrowX, arrowY + 3.0f);
        arrow.lineTo(arrowX + 5.0f, arrowY - 3.0f);
        arrow.closeSubPath();

        g.setColour(kAccentAmber);
        g.fillPath(arrow);
    }

    //==========================================================================
    // Label
    //==========================================================================

    void drawLabel(juce::Graphics& g, juce::Label& label) override
    {
        // Apply our secondary text color
        label.setColour(juce::Label::textColourId, kTextSecondary);

        // Delegate to the default JUCE label drawing
        LookAndFeel_V4::drawLabel(g, label);
    }

    //==========================================================================
    // Helper: Animated hue color for active section glow
    //==========================================================================

    /**
     * Returns a rainbow-cycling color based on system time.
     * Cycles through HSV hues over ~4 seconds for a smooth animated effect.
     */
    static juce::Colour getAnimatedHueColor(float alpha)
    {
        auto ms = juce::Time::getMillisecondCounter();
        float phase = (float)(ms % 4000) / 4000.0f;
        return juce::Colour::fromHSV(phase, 0.65f, 1.0f, alpha);
    }

    //==========================================================================
    // Helper: Section Panel -- with inner glow, highlight line, accent bar
    //==========================================================================

    /**
     * Draws a titled section panel with a rounded rectangle background
     * and a border. The title is rendered in uppercase text.
     */
    void drawSectionPanel(juce::Graphics& g,
                          juce::Rectangle<float> bounds,
                          const juce::String& title,
                          bool isActive = false)
    {
        const float cornerRadius = 9.0f;

        juce::ColourGradient panelGrad(kPanelBgRaised, bounds.getCentreX(), bounds.getY(),
                                       kPanelBg, bounds.getCentreX(), bounds.getBottom(),
                                       false);
        g.setGradientFill(panelGrad);
        g.fillRoundedRectangle(bounds, cornerRadius);

        // Inner glow gradient along top edge
        {
            juce::Colour glowTint = isActive
                ? getAnimatedHueColor(0.10f)
                : kAccentAmber.withAlpha(0.06f);

            juce::ColourGradient innerGlow(glowTint,
                                           bounds.getCentreX(), bounds.getY(),
                                           juce::Colours::transparentBlack,
                                           bounds.getCentreX(), bounds.getY() + 30.0f,
                                           false);
            g.setGradientFill(innerGlow);
            g.fillRoundedRectangle(bounds.getX(), bounds.getY(), bounds.getWidth(), 30.0f, cornerRadius);
        }

        g.setColour(kPanelBorder);
        g.drawRoundedRectangle(bounds, cornerRadius, 1.0f);
        g.setColour(juce::Colours::black.withAlpha(0.25f));
        g.drawRoundedRectangle(bounds.translated(0.0f, 1.0f).reduced(0.5f), cornerRadius, 1.0f);

        // Top edge highlight line (1px bright)
        {
            g.setColour(kPanelHairline.withAlpha(0.25f));
            g.drawHorizontalLine((int)bounds.getY(), bounds.getX() + cornerRadius, bounds.getRight() - cornerRadius);
        }

        // Animated rainbow glow border when section is active
        if (isActive)
        {
            // Outer glow halo
            g.setColour(getAnimatedHueColor(0.10f));
            g.drawRoundedRectangle(bounds.expanded(1.5f), cornerRadius + 1.0f, 3.5f);

            // Main glow border
            g.setColour(getAnimatedHueColor(0.40f));
            g.drawRoundedRectangle(bounds.reduced(0.5f), cornerRadius, 1.5f);
        }

        // Title text: compact uppercase with accent guide.
        if (title.isNotEmpty())
        {
            juce::Font titleFont(11.0f, juce::Font::bold);
            g.setFont(titleFont);
            g.setColour(isActive ? getAnimatedHueColor(0.85f) : kTextSecondary);

            juce::Rectangle<float> textArea(bounds.getX() + 12.0f,
                                            bounds.getY() + 8.0f,
                                            bounds.getWidth() - 24.0f,
                                            16.0f);

            g.drawText(title.toUpperCase(), textArea, juce::Justification::centredLeft, true);

            // Gradient-faded accent bar (56px wide, fading out)
            {
                juce::Colour barColor = isActive ? getAnimatedHueColor(0.85f) : kAccentAmber.withAlpha(0.85f);
                juce::ColourGradient accentGrad(barColor,
                                                bounds.getX() + 12.0f, bounds.getY() + 28.0f,
                                                barColor.withAlpha(0.0f),
                                                bounds.getX() + 68.0f, bounds.getY() + 28.0f,
                                                false);
                g.setGradientFill(accentGrad);
                g.fillRoundedRectangle(bounds.getX() + 12.0f, bounds.getY() + 28.0f, 56.0f, 2.0f, 1.0f);
            }
        }
    }

    //==========================================================================
    // Helper: Header Bar -- gradient bg, accent mark, version badge, glow line
    //==========================================================================

    /**
     * Draws a dark header bar at the top of the editor with the plugin name
     * and company branding.
     */
    void drawHeaderBar(juce::Graphics& g, int width)
    {
        const float headerHeight = 56.0f;

        // Gradient header background
        {
            juce::ColourGradient headerGrad(kHeaderBg.brighter(0.04f), (float)width * 0.5f, 0.0f,
                                            kHeaderBg, (float)width * 0.5f, headerHeight,
                                            false);
            g.setGradientFill(headerGrad);
            g.fillRect(0.0f, 0.0f, (float)width, headerHeight);
        }

        // Amber vertical accent mark before "AudioQ" (logo-like)
        {
            g.setColour(kAccentAmber);
            g.fillRoundedRectangle(12.0f, 8.0f, 3.0f, 20.0f, 1.5f);
        }

        // Plugin name
        juce::Font nameFont(24.0f, juce::Font::bold);
        g.setFont(nameFont);
        g.setColour(kTextPrimary);
        g.drawText("AudioQ",
                   juce::Rectangle<float>(22.0f, 4.0f, 220.0f, 28.0f),
                   juce::Justification::centredLeft, true);

        juce::Font subFont(11.0f, juce::Font::plain);
        g.setFont(subFont);
        g.setColour(kTextMuted);
        g.drawText("Sample sculptor / dynamic audio tool",
                   juce::Rectangle<float>(24.0f, 27.0f, 320.0f, 18.0f),
                   juce::Justification::centredLeft, true);

        // Version badge "v1.0"
        {
            juce::Font versionFont(9.0f, juce::Font::bold);
            g.setFont(versionFont);
            auto vBadge = juce::Rectangle<float>(250.0f, 8.0f, 32.0f, 16.0f);
            g.setColour(kPanelBorder.withAlpha(0.6f));
            g.fillRoundedRectangle(vBadge, 8.0f);
            g.setColour(kTextMuted);
            g.drawText("v1.0", vBadge, juce::Justification::centred, true);
        }

        // Studio Chain badge
        juce::Font badgeFont(10.0f, juce::Font::bold);
        g.setFont(badgeFont);
        auto badge = juce::Rectangle<float>((float)width - 136.0f, 15.0f, 116.0f, 24.0f);
        g.setColour(kPanelBgRaised);
        g.fillRoundedRectangle(badge, 12.0f);
        g.setColour(kPanelBorder);
        g.drawRoundedRectangle(badge, 12.0f, 1.0f);
        g.setColour(kAccentAmber);
        g.drawText("STUDIO CHAIN", badge, juce::Justification::centred, true);

        // Amber glow line along bottom separator
        {
            juce::ColourGradient glowLine(juce::Colours::transparentBlack, 0.0f, headerHeight - 1.0f,
                                          juce::Colours::transparentBlack, (float)width, headerHeight - 1.0f,
                                          false);
            glowLine.addColour(0.2, kAccentAmber.withAlpha(0.0f));
            glowLine.addColour(0.4, kAccentAmber.withAlpha(0.20f));
            glowLine.addColour(0.5, kAccentAmber.withAlpha(0.30f));
            glowLine.addColour(0.6, kAccentAmber.withAlpha(0.20f));
            glowLine.addColour(0.8, kAccentAmber.withAlpha(0.0f));
            g.setGradientFill(glowLine);
            g.fillRect(0.0f, headerHeight - 2.0f, (float)width, 3.0f);
        }

        // Separator line
        g.setColour(kPanelBorder);
        g.drawHorizontalLine((int)headerHeight - 1, 0.0f, (float)width);
    }
};
