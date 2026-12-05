#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "PluginProcessor.h"

// Live reduction graph: desired cut per frequency (log axis), ~30 fps.
class ReductionView final : public juce::Component, private juce::Timer {
public:
    explicit ReductionView(const ZeroResProcessor& p);
    void paint(juce::Graphics& g) override;

private:
    void timerCallback() override;
    const ZeroResProcessor& proc_;
    std::vector<float> curve_, peak_;
};

// First version: live graph + host-generic controls. Custom UI comes later.
class ZeroResEditor final : public juce::AudioProcessorEditor {
public:
    explicit ZeroResEditor(ZeroResProcessor& p);
    void resized() override;
    void paint(juce::Graphics& g) override;

private:
    ReductionView graph_;
    juce::GenericAudioProcessorEditor generic_;
    juce::Viewport viewport_;
};
