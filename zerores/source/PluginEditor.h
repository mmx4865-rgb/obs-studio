#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include "PluginProcessor.h"
#include "ui/GraphView.h"
#include "ui/Theme.h"
#include "ui/Widgets.h"

class ZeroResEditor final : public juce::AudioProcessorEditor, private juce::Timer {
public:
    explicit ZeroResEditor(ZeroResProcessor& p);
    ~ZeroResEditor() override;
    void paint(juce::Graphics& g) override;
    void resized() override;

private:
    void timerCallback() override;
    void refreshAB();

    ZeroResProcessor& proc;
    zrui::LookAndFeel lnf;
    juce::TooltipWindow tooltips{this, 600};

    // header
    juce::Label title;
    zrui::Segmented mode;
    juce::ComboBox presets;
    juce::TextButton abA{"A"}, abB{"B"}, abCopy{"A>B"};
    zrui::Toggle sidechain;
    juce::Label scStatus;

    // main controls
    zrui::Knob depth, detail, attack, release;
    zrui::GraphView graph;
    juce::ComboBox range;

    // side panel
    zrui::Section secStereo{"Stereo"}, secTilt{"Tilt  (low / high)"}, secScale{"Scale"};
    zrui::Segmented stereoMode;
    zrui::BarSlider link;
    juce::Label tiltLabels[3];
    zrui::BarSlider tDetLo, tDetHi, tAtkLo, tAtkHi, tRelLo, tRelHi;
    zrui::BarSlider maxCut;

    // footer
    zrui::Toggle bypass, delta;
    zrui::BarSlider mix, out;
    juce::Label status;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ZeroResEditor)
};
