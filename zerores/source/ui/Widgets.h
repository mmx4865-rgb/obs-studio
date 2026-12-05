#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "Theme.h"

namespace zrui {

using APVTS = juce::AudioProcessorValueTreeState;

// Rotary knob with a caption above and an editable value below.
class Knob final : public juce::Component {
public:
    Knob(APVTS& s, const juce::String& id, const juce::String& caption, const juce::String& tip)
    {
        slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 64, 18);
        slider.setRotaryParameters(juce::MathConstants<float>::pi * 1.25f, juce::MathConstants<float>::pi * 2.75f, true);
        slider.setTooltip(tip);
        label.setText(caption, juce::dontSendNotification);
        label.setFont(font(12.0f, true));
        label.setColour(juce::Label::textColourId, col::dim);
        label.setJustificationType(juce::Justification::centred);
        addAndMakeVisible(slider);
        addAndMakeVisible(label);
        att = std::make_unique<APVTS::SliderAttachment>(s, id, slider);
    }
    void resized() override
    {
        auto r = getLocalBounds();
        label.setBounds(r.removeFromTop(16));
        slider.setBounds(r);
    }
    juce::Slider slider;

private:
    juce::Label label;
    std::unique_ptr<APVTS::SliderAttachment> att;
};

// Compact horizontal bar slider (value text inside), optional caption at left.
class BarSlider final : public juce::Component {
public:
    BarSlider(APVTS& s, const juce::String& id, const juce::String& caption, const juce::String& tip,
              int captionWidth = 0)
        : captionW(captionWidth)
    {
        slider.setSliderStyle(juce::Slider::LinearBar);
        slider.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 0, 0);
        slider.setTooltip(tip);
        slider.setColour(juce::Slider::textBoxTextColourId, col::text);
        addAndMakeVisible(slider);
        if (captionW > 0) {
            label.setText(caption, juce::dontSendNotification);
            label.setFont(font(12.0f));
            label.setColour(juce::Label::textColourId, col::dim);
            addAndMakeVisible(label);
        }
        att = std::make_unique<APVTS::SliderAttachment>(s, id, slider);
    }
    void resized() override
    {
        auto r = getLocalBounds();
        if (captionW > 0) label.setBounds(r.removeFromLeft(captionW));
        slider.setBounds(r);
    }
    juce::Slider slider;

private:
    int captionW;
    juce::Label label;
    std::unique_ptr<APVTS::SliderAttachment> att;
};

// Segmented buttons for a choice or bool parameter: segment i <-> value i.
class Segmented final : public juce::Component {
public:
    Segmented(APVTS& s, const juce::String& id, const juce::StringArray& names, const juce::String& tip)
    {
        auto* param = s.getParameter(id);
        jassert(param != nullptr);
        for (int i = 0; i < names.size(); ++i) {
            auto* b = buttons.add(new juce::TextButton(names[i]));
            b->setClickingTogglesState(false);
            b->setTooltip(tip);
            b->onClick = [this, i] { att->setValueAsCompleteGesture((float)i); };
            addAndMakeVisible(b);
        }
        att = std::make_unique<juce::ParameterAttachment>(*param, [this](float v) { show((int)std::lround(v)); });
        att->sendInitialUpdate();
    }
    void resized() override
    {
        auto r = getLocalBounds();
        const int w = r.getWidth() / std::max(1, buttons.size());
        for (int i = 0; i < buttons.size(); ++i)
            buttons[i]->setBounds(i == buttons.size() - 1 ? r : r.removeFromLeft(w).withTrimmedRight(2));
    }

private:
    void show(int idx)
    {
        for (int i = 0; i < buttons.size(); ++i) buttons[i]->setToggleState(i == idx, juce::dontSendNotification);
    }
    juce::OwnedArray<juce::TextButton> buttons;
    std::unique_ptr<juce::ParameterAttachment> att;
};

// On/off pill bound to a bool parameter.
class Toggle final : public juce::TextButton {
public:
    Toggle(APVTS& s, const juce::String& id, const juce::String& text, const juce::String& tip,
           juce::Colour onColour = col::accent)
        : juce::TextButton(text)
    {
        setClickingTogglesState(true);
        setTooltip(tip);
        setColour(juce::TextButton::buttonOnColourId, onColour);
        att = std::make_unique<APVTS::ButtonAttachment>(s, id, *this);
    }

private:
    std::unique_ptr<APVTS::ButtonAttachment> att;
};

// Small upper-case section caption with a rule.
class Section final : public juce::Component {
public:
    explicit Section(const juce::String& t) : title(t) {}
    void paint(juce::Graphics& g) override
    {
        g.setColour(col::dim);
        g.setFont(font(11.0f, true));
        g.drawText(title.toUpperCase(), getLocalBounds(), juce::Justification::centredLeft);
        const int tw = (int)juce::GlyphArrangement::getStringWidth(font(11.0f, true), title.toUpperCase()) + 8;
        g.setColour(col::panelEdge);
        g.drawHorizontalLine(getHeight() / 2, (float)tw, (float)getWidth());
    }

private:
    juce::String title;
};

}  // namespace zrui
