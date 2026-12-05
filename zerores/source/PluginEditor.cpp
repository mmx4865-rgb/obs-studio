#include "PluginEditor.h"

using namespace juce;

namespace {
constexpr float kFMin = 20.0f, kFMax = 20000.0f, kDbRange = 18.0f;
float xForFreq(float f, float w) { return w * std::log(f / kFMin) / std::log(kFMax / kFMin); }
}  // namespace

ReductionView::ReductionView(const ZeroResProcessor& p) : proc_(p) { startTimerHz(30); }

void ReductionView::timerCallback()
{
    const int n = proc_.engine().numFine();
    if ((int)curve_.size() != n) {
        curve_.assign(n, 0.0f);
        peak_.assign(n, 0.0f);
    }
    proc_.engine().copyDisplayCurve(curve_.data(), n);
    for (int i = 0; i < n; ++i) peak_[i] = std::max(curve_[i], peak_[i] - 0.3f);   // slow-falling hold
    repaint();
}

void ReductionView::paint(Graphics& g)
{
    const auto b = getLocalBounds().toFloat();
    g.fillAll(Colour(0xff1b1f24));
    g.setFont(11.0f);
    for (float f : {50.f, 100.f, 200.f, 500.f, 1000.f, 2000.f, 5000.f, 10000.f}) {
        const float x = xForFreq(f, b.getWidth());
        g.setColour(Colour(0xff2c323a));
        g.drawVerticalLine((int)x, 0.0f, b.getHeight());
        g.setColour(Colour(0xff7d8794));
        g.drawText(f >= 1000 ? String(f / 1000, 0) + "k" : String((int)f), (int)x + 2, 2, 40, 12, Justification::left);
    }
    for (float db : {-3.f, -6.f, -9.f, -12.f, -15.f}) {
        const float y = -db / kDbRange * b.getHeight();
        g.setColour(Colour(0xff2c323a));
        g.drawHorizontalLine((int)y, 0.0f, b.getWidth());
        g.setColour(Colour(0xff7d8794));
        g.drawText(String((int)db), (int)b.getWidth() - 28, (int)y - 12, 26, 12, Justification::right);
    }
    const auto& ff = proc_.engine().fineFreqs();
    const int n = std::min((int)ff.size(), (int)curve_.size());
    if (n < 2) return;
    auto pathFor = [&](const std::vector<float>& v, bool closed) {
        Path p;
        p.startNewSubPath(xForFreq((float)ff[0], b.getWidth()), closed ? 0.0f : v[0] / kDbRange * b.getHeight());
        for (int i = 0; i < n; ++i)
            p.lineTo(xForFreq((float)ff[i], b.getWidth()), std::min(v[i], kDbRange) / kDbRange * b.getHeight());
        if (closed) p.lineTo(xForFreq((float)ff[n - 1], b.getWidth()), 0.0f);
        return p;
    };
    g.setColour(Colour(0x553fa7ff));
    g.fillPath(pathFor(curve_, true));
    g.setColour(Colour(0xff3fa7ff));
    g.strokePath(pathFor(curve_, false), PathStrokeType(1.5f));
    g.setColour(Colour(0x66ffffff));
    g.strokePath(pathFor(peak_, false), PathStrokeType(1.0f));
    g.setColour(Colour(0xffc8d0da));
    g.drawText("gain reduction (zero latency)", 6, (int)b.getHeight() - 16, 220, 14, Justification::left);
}

ZeroResEditor::ZeroResEditor(ZeroResProcessor& p) : AudioProcessorEditor(p), graph_(p), generic_(p)
{
    addAndMakeVisible(graph_);
    viewport_.setViewedComponent(&generic_, false);
    viewport_.setScrollBarsShown(true, false);
    addAndMakeVisible(viewport_);
    setResizable(true, true);
    setResizeLimits(520, 420, 1600, 1200);
    setSize(720, 640);
}

void ZeroResEditor::paint(Graphics& g) { g.fillAll(Colour(0xff111418)); }

void ZeroResEditor::resized()
{
    auto r = getLocalBounds();
    graph_.setBounds(r.removeFromTop(220).reduced(6));
    viewport_.setBounds(r);
    generic_.setSize(r.getWidth() - viewport_.getScrollBarThickness(), generic_.getHeight());
}
