#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_basics/juce_audio_basics.h>

#include "dsp/Engine.h"

class ZeroResProcessor final : public juce::AudioProcessor {
public:
    ZeroResProcessor();
    ~ZeroResProcessor() override = default;

    // ---- AudioProcessor
    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    using AudioProcessor::processBlock;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    juce::AudioProcessorParameter* getBypassParameter() const override { return bypassParam_; }

    // ---- for the editor
    juce::AudioProcessorValueTreeState apvts;
    const zerores::Engine& engine() const { return engine_; }
    zerores::Params readParams() const;
    bool isSidechainConnected() const;

    // factory presets (message thread)
    void applyPreset(int index);
    int currentPreset() const { return (int)apvts.state.getProperty("preset", 0); }

    // A/B compare (message thread)
    int abSlot() const { return abSlot_; }
    void selectAB(int slot);
    void copyABToOther();

    static constexpr int kStateVersion = 1;

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();
    juce::ValueTree abState_[2];
    int abSlot_ = 0;
    void processChunk(juce::AudioBuffer<float>& buffer, int start, int n);

    zerores::Engine engine_;
    juce::AudioBuffer<float> dry_;
    juce::SmoothedValue<float> wetGain_, dryGain_, outGain_;
    int maxBlock_ = 0;
    int engineChannels_ = 0;

    juce::AudioParameterBool* bypassParam_ = nullptr;
    struct Raw {
        std::atomic<float>*mode, *depth, *detail, *attack, *release, *tDetLo, *tDetHi, *tAtkLo,
            *tAtkHi, *tRelLo, *tRelHi, *maxCut, *link, *midSide, *lowCut, *highCut, *mix, *out,
            *delta, *sidechain;
        std::atomic<float>*nodeOn[zerores::Params::kNodes], *nodeFreq[zerores::Params::kNodes],
            *nodeGain[zerores::Params::kNodes], *nodeWidth[zerores::Params::kNodes];
    } raw_{};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ZeroResProcessor)
};
