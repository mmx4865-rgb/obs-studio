#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "../PluginProcessor.h"

namespace zrui {

// Frequency graph:
//  - faint input spectrum (background)
//  - live gain reduction (amber, below the zero line)
//  - sensitivity curve ("inverse EQ", teal) with 4 draggable nodes
//  - low/high cut handles limiting the processing range
// Mouse: drag node = freq/sensitivity, wheel on node = width,
//        double-click node = on/off, double-click empty = add node,
//        right-click node = menu, drag range handles = low/high cut.
class GraphView final : public juce::Component, private juce::Timer {
public:
    explicit GraphView(ZeroResProcessor& p);
    ~GraphView() override;

    void paint(juce::Graphics& g) override;
    void mouseMove(const juce::MouseEvent& e) override;
    void mouseExit(const juce::MouseEvent& e) override;
    void mouseDown(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    void mouseUp(const juce::MouseEvent& e) override;
    void mouseDoubleClick(const juce::MouseEvent& e) override;
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override;

    void setDisplayRangeDb(float db) { reductionRange = db; repaint(); }

private:
    enum { kLowCut = 4, kHighCut = 5 };
    void timerCallback() override;

    juce::Rectangle<float> plotArea() const;
    float xForFreq(float f) const;
    float freqForX(float x) const;
    float zeroY() const;
    float yForSens(float db) const;       // sensitivity curve scale (+/-24 dB)
    float sensForY(float y) const;
    float yForGr(float db) const;         // reduction scale (0..reductionRange)
    float yForSpec(float db) const;       // spectrum scale (-96..0 dB)
    juce::Point<float> handlePos(int id, const zerores::Params& p) const;
    int hitTest(juce::Point<float> pos) const;
    juce::RangedAudioParameter* param(const juce::String& id) const;
    void setParam(const juce::String& id, float realValue);
    juce::String nodeId(int n, const char* what) const { return "node" + juce::String(n + 1) + what; }
    void beginDrag(int id);
    void endDrag();
    void showNodeMenu(int n);

    ZeroResProcessor& proc;
    std::vector<float> gr, grPeak, spec;
    int hover = -1, dragging = -1, selected = -1;
    float reductionRange = 18.0f;
    juce::StringArray dragIds;
};

}  // namespace zrui
