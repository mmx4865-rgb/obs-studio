#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

namespace zrui {

namespace col {
const juce::Colour bg{0xff14171c};
const juce::Colour panel{0xff1b1f26};
const juce::Colour panelEdge{0xff2a303a};
const juce::Colour grid{0xff252a33};
const juce::Colour text{0xffd8dde5};
const juce::Colour dim{0xff8a93a1};
const juce::Colour accent{0xff35c4b0};      // teal: controls, sensitivity curve
const juce::Colour reduction{0xffff9f43};   // amber: gain reduction
const juce::Colour warn{0xffff6b6b};
inline juce::Colour node(int i)
{
    static const juce::Colour c[] = {juce::Colour(0xff35c4b0), juce::Colour(0xffffc857),
                                     juce::Colour(0xff9b8cff), juce::Colour(0xffff6b8a)};
    return c[i & 3];
}
}  // namespace col

inline juce::Font font(float size, bool bold = false)
{
    return juce::Font(juce::FontOptions(size, bold ? juce::Font::bold : juce::Font::plain));
}

class LookAndFeel final : public juce::LookAndFeel_V4 {
public:
    LookAndFeel()
    {
        setColour(juce::ResizableWindow::backgroundColourId, col::bg);
        setColour(juce::Slider::textBoxTextColourId, col::text);
        setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour(juce::Slider::textBoxBackgroundColourId, col::panel);
        setColour(juce::Slider::textBoxHighlightColourId, col::accent.withAlpha(0.4f));
        setColour(juce::Label::textColourId, col::text);
        setColour(juce::ComboBox::backgroundColourId, col::panel);
        setColour(juce::ComboBox::outlineColourId, col::panelEdge);
        setColour(juce::ComboBox::textColourId, col::text);
        setColour(juce::ComboBox::arrowColourId, col::dim);
        setColour(juce::PopupMenu::backgroundColourId, col::panel);
        setColour(juce::PopupMenu::textColourId, col::text);
        setColour(juce::PopupMenu::highlightedBackgroundColourId, col::accent.withAlpha(0.3f));
        setColour(juce::TextButton::buttonColourId, col::panel);
        setColour(juce::TextButton::buttonOnColourId, col::accent);
        setColour(juce::TextButton::textColourOffId, col::dim);
        setColour(juce::TextButton::textColourOnId, col::bg);
        setColour(juce::TooltipWindow::backgroundColourId, col::panel.brighter(0.1f));
        setColour(juce::TooltipWindow::textColourId, col::text);
        setColour(juce::TooltipWindow::outlineColourId, col::panelEdge);
        setColour(juce::TextEditor::backgroundColourId, col::panel);
        setColour(juce::TextEditor::textColourId, col::text);
        setColour(juce::TextEditor::highlightColourId, col::accent.withAlpha(0.4f));
        setColour(juce::CaretComponent::caretColourId, col::accent);
    }

    void drawRotarySlider(juce::Graphics& g, int x, int y, int w, int h, float pos, float a0, float a1,
                          juce::Slider& s) override
    {
        const auto bounds = juce::Rectangle<float>((float)x, (float)y, (float)w, (float)h).reduced(4.0f);
        const float r = std::min(bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const auto c = bounds.getCentre();
        const float thick = std::max(3.0f, r * 0.12f);
        const float ang = a0 + pos * (a1 - a0);
        juce::Path track, value;
        track.addCentredArc(c.x, c.y, r - thick, r - thick, 0.0f, a0, a1, true);
        value.addCentredArc(c.x, c.y, r - thick, r - thick, 0.0f, a0, ang, true);
        const juce::PathStrokeType st(thick, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
        g.setColour(col::grid.brighter(0.15f));
        g.strokePath(track, st);
        g.setColour(s.isEnabled() ? col::accent : col::dim);
        g.strokePath(value, st);
        const float kr = r - thick * 2.2f;
        g.setColour(col::panel.brighter(0.08f));
        g.fillEllipse(c.x - kr, c.y - kr, kr * 2, kr * 2);
        g.setColour(col::panelEdge);
        g.drawEllipse(c.x - kr, c.y - kr, kr * 2, kr * 2, 1.0f);
        const juce::Point<float> tip(c.x + std::sin(ang) * kr * 0.75f, c.y - std::cos(ang) * kr * 0.75f);
        g.setColour(col::text);
        g.drawLine(c.x + std::sin(ang) * kr * 0.25f, c.y - std::cos(ang) * kr * 0.25f, tip.x, tip.y, 2.0f);
    }

    void drawLinearSlider(juce::Graphics& g, int x, int y, int w, int h, float sliderPos, float, float,
                          juce::Slider::SliderStyle style, juce::Slider& s) override
    {
        if (style != juce::Slider::LinearBar) {
            LookAndFeel_V4::drawLinearSlider(g, x, y, w, h, sliderPos, 0, 0, style, s);
            return;
        }
        const auto b = juce::Rectangle<float>((float)x, (float)y, (float)w, (float)h);
        g.setColour(col::panel.brighter(0.04f));
        g.fillRoundedRectangle(b, 4.0f);
        // bipolar ranges fill from the centre (zero), others from the left
        const double zero = s.getMinimum() < 0.0 && s.getMaximum() > 0.0 ? s.valueToProportionOfLength(0.0) : 0.0;
        const float zx = b.getX() + (float)zero * b.getWidth();
        const float vx = sliderPos;
        g.setColour((s.isEnabled() ? col::accent : col::dim).withAlpha(0.55f));
        g.fillRoundedRectangle(juce::Rectangle<float>(std::min(zx, vx), b.getY(), std::abs(vx - zx), b.getHeight()), 4.0f);
        if (zero > 0.0) {
            g.setColour(col::dim.withAlpha(0.6f));
            g.drawVerticalLine((int)zx, b.getY(), b.getBottom());
        }
        g.setColour(col::panelEdge);
        g.drawRoundedRectangle(b.reduced(0.5f), 4.0f, 1.0f);
    }

    juce::Label* createSliderTextBox(juce::Slider& s) override
    {
        auto* l = LookAndFeel_V4::createSliderTextBox(s);
        l->setFont(font(12.0f));
        l->setJustificationType(juce::Justification::centred);
        return l;
    }

    void drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour&, bool over, bool down) override
    {
        const auto r = b.getLocalBounds().toFloat().reduced(0.5f);
        const bool on = b.getToggleState();
        auto c = on ? (b.findColour(juce::TextButton::buttonOnColourId)) : col::panel.brighter(0.04f);
        if (over) c = c.brighter(0.08f);
        if (down) c = c.darker(0.1f);
        g.setColour(c);
        g.fillRoundedRectangle(r, 5.0f);
        g.setColour(on ? c.brighter(0.2f) : col::panelEdge);
        g.drawRoundedRectangle(r, 5.0f, 1.0f);
    }

    juce::Font getTextButtonFont(juce::TextButton&, int h) override { return font(std::min(13.0f, h * 0.55f), true); }
    juce::Font getComboBoxFont(juce::ComboBox&) override { return font(13.0f); }
    juce::Font getPopupMenuFont() override { return font(13.0f); }
    juce::Font getLabelFont(juce::Label& l) override { return l.getFont(); }
};

}  // namespace zrui
