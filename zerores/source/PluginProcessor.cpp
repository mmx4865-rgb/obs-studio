#include "PluginProcessor.h"

#include "PluginEditor.h"
#include "Presets.h"

using namespace juce;

namespace {
// Parameter IDs are part of saved sessions and automation: never rename.
// Bump the version hint only when adding new parameters.
constexpr int kV = 1;

NormalisableRange<float> freqRange(float lo, float hi)
{
    NormalisableRange<float> r(lo, hi);
    r.setSkewForCentre(std::sqrt(lo * hi));
    return r;
}
}  // namespace

ZeroResProcessor::ZeroResProcessor()
    : AudioProcessor(BusesProperties()
                         .withInput("Input", AudioChannelSet::stereo(), true)
                         .withOutput("Output", AudioChannelSet::stereo(), true)
                         // optional, off by default: hosts that only like one
                         // input bus (or mono/stereo aux only, e.g. OBS) work.
                         .withInput("Sidechain", AudioChannelSet::stereo(), false)),
      apvts(*this, nullptr, "ZeroRes", createLayout())
{
    auto get = [this](const char* id) { return apvts.getRawParameterValue(id); };
    raw_.mode = get("mode");
    raw_.depth = get("depth");
    raw_.detail = get("detail");
    raw_.attack = get("attack");
    raw_.release = get("release");
    raw_.tDetLo = get("tiltDetailLo");
    raw_.tDetHi = get("tiltDetailHi");
    raw_.tAtkLo = get("tiltAttackLo");
    raw_.tAtkHi = get("tiltAttackHi");
    raw_.tRelLo = get("tiltReleaseLo");
    raw_.tRelHi = get("tiltReleaseHi");
    raw_.maxCut = get("maxCut");
    raw_.link = get("link");
    raw_.midSide = get("midSide");
    raw_.lowCut = get("lowCut");
    raw_.highCut = get("highCut");
    raw_.mix = get("mix");
    raw_.out = get("out");
    raw_.delta = get("delta");
    raw_.sidechain = get("sidechain");
    for (int i = 0; i < zerores::Params::kNodes; ++i) {
        const String n(i + 1);
        raw_.nodeOn[i] = get(("node" + n + "On").toRawUTF8());
        raw_.nodeFreq[i] = get(("node" + n + "Freq").toRawUTF8());
        raw_.nodeGain[i] = get(("node" + n + "Gain").toRawUTF8());
        raw_.nodeWidth[i] = get(("node" + n + "Width").toRawUTF8());
    }
    bypassParam_ = dynamic_cast<AudioParameterBool*>(apvts.getParameter("bypass"));
}

AudioProcessorValueTreeState::ParameterLayout ZeroResProcessor::createLayout()
{
    using F = AudioParameterFloat;
    using B = AudioParameterBool;
    using C = AudioParameterChoice;
    std::vector<std::unique_ptr<RangedAudioParameter>> p;
    auto knob = [](float step) { return NormalisableRange<float>(0.0f, 10.0f, step); };
    auto pct = AudioParameterFloatAttributes().withLabel("%");
    auto db = AudioParameterFloatAttributes().withLabel("dB");
    auto hz = AudioParameterFloatAttributes().withLabel("Hz");

    p.push_back(std::make_unique<C>(ParameterID{"mode", kV}, "Mode", StringArray{"Soft", "Hard"}, 0));
    p.push_back(std::make_unique<F>(ParameterID{"depth", kV}, "Depth", knob(0.01f), 5.0f));
    p.push_back(std::make_unique<F>(ParameterID{"detail", kV}, "Detail", knob(0.01f), 5.0f));
    p.push_back(std::make_unique<F>(ParameterID{"attack", kV}, "Attack", knob(0.01f), 4.0f));
    p.push_back(std::make_unique<F>(ParameterID{"release", kV}, "Release", knob(0.01f), 4.0f));
    for (auto [id, name] : {std::pair{"tiltDetail", "Detail Tilt"}, {"tiltAttack", "Attack Tilt"},
                            {"tiltRelease", "Release Tilt"}}) {
        p.push_back(std::make_unique<F>(ParameterID{String(id) + "Lo", kV}, String(name) + " Low",
                                        NormalisableRange<float>(-1.0f, 1.0f, 0.01f), 0.0f));
        p.push_back(std::make_unique<F>(ParameterID{String(id) + "Hi", kV}, String(name) + " High",
                                        NormalisableRange<float>(-1.0f, 1.0f, 0.01f), 0.0f));
    }
    p.push_back(std::make_unique<F>(ParameterID{"maxCut", kV}, "Max Cut",
                                    NormalisableRange<float>(0.0f, 40.0f, 0.1f), 40.0f, db));
    p.push_back(std::make_unique<F>(ParameterID{"link", kV}, "Stereo Link",
                                    NormalisableRange<float>(0.0f, 100.0f, 1.0f), 100.0f, pct));
    p.push_back(std::make_unique<B>(ParameterID{"midSide", kV}, "Mid/Side", false));
    p.push_back(std::make_unique<F>(ParameterID{"lowCut", kV}, "Low Cut", freqRange(20.0f, 2000.0f), 150.0f, hz));
    p.push_back(std::make_unique<F>(ParameterID{"highCut", kV}, "High Cut", freqRange(1000.0f, 20000.0f), 16000.0f, hz));
    for (int i = 1; i <= zerores::Params::kNodes; ++i) {
        const String n(i);
        const float defF[] = {250.0f, 1000.0f, 3000.0f, 8000.0f};
        p.push_back(std::make_unique<B>(ParameterID{"node" + n + "On", kV}, "Node " + n + " On", false));
        p.push_back(std::make_unique<F>(ParameterID{"node" + n + "Freq", kV}, "Node " + n + " Freq",
                                        freqRange(20.0f, 20000.0f), defF[i - 1], hz));
        p.push_back(std::make_unique<F>(ParameterID{"node" + n + "Gain", kV}, "Node " + n + " Gain",
                                        NormalisableRange<float>(-24.0f, 24.0f, 0.1f), 0.0f, db));
        p.push_back(std::make_unique<F>(ParameterID{"node" + n + "Width", kV}, "Node " + n + " Width",
                                        NormalisableRange<float>(0.1f, 4.0f, 0.01f), 1.0f,
                                        AudioParameterFloatAttributes().withLabel("oct")));
    }
    p.push_back(std::make_unique<F>(ParameterID{"mix", kV}, "Mix", NormalisableRange<float>(0.0f, 100.0f, 0.1f), 100.0f, pct));
    p.push_back(std::make_unique<F>(ParameterID{"out", kV}, "Output", NormalisableRange<float>(-24.0f, 24.0f, 0.1f), 0.0f, db));
    p.push_back(std::make_unique<B>(ParameterID{"delta", kV}, "Delta", false));
    p.push_back(std::make_unique<B>(ParameterID{"sidechain", kV}, "External Sidechain", false));
    p.push_back(std::make_unique<B>(ParameterID{"bypass", kV}, "Bypass", false));
    return {p.begin(), p.end()};
}

bool ZeroResProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();
    if (in != out) return false;
    if (in != AudioChannelSet::mono() && in != AudioChannelSet::stereo()) return false;
    if (layouts.inputBuses.size() > 1) {
        const auto sc = layouts.getChannelSet(true, 1);
        if (!sc.isDisabled() && sc != AudioChannelSet::mono() && sc != AudioChannelSet::stereo())
            return false;
    }
    return true;
}

zerores::Params ZeroResProcessor::readParams() const
{
    zerores::Params p;
    p.mode = raw_.mode->load() > 0.5f ? zerores::Params::Mode::Hard : zerores::Params::Mode::Soft;
    p.depth = raw_.depth->load();
    p.detail = raw_.detail->load();
    p.attack = raw_.attack->load();
    p.release = raw_.release->load();
    p.tiltDetailLo = raw_.tDetLo->load();
    p.tiltDetailHi = raw_.tDetHi->load();
    p.tiltAttackLo = raw_.tAtkLo->load();
    p.tiltAttackHi = raw_.tAtkHi->load();
    p.tiltReleaseLo = raw_.tRelLo->load();
    p.tiltReleaseHi = raw_.tRelHi->load();
    p.maxCutDb = raw_.maxCut->load();
    p.link = raw_.link->load() / 100.0f;
    p.midSide = raw_.midSide->load() > 0.5f;
    p.lowCut = raw_.lowCut->load();
    p.highCut = raw_.highCut->load();
    for (int i = 0; i < zerores::Params::kNodes; ++i) {
        p.nodes[i].on = raw_.nodeOn[i]->load() > 0.5f;
        p.nodes[i].freq = raw_.nodeFreq[i]->load();
        p.nodes[i].gainDb = raw_.nodeGain[i]->load();
        p.nodes[i].widthOct = raw_.nodeWidth[i]->load();
    }
    return p;
}

void ZeroResProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    maxBlock_ = std::max(1, samplesPerBlock);
    engineChannels_ = std::clamp(getMainBusNumInputChannels(), 1, 2);
    engine_.setNonRealtime(isNonRealtime());
    engine_.setParams(readParams());
    engine_.prepare(sampleRate, engineChannels_);
    dry_.setSize(2, maxBlock_);
    for (auto* s : {&wetGain_, &dryGain_, &outGain_}) s->reset(sampleRate, 0.02);
    wetGain_.setCurrentAndTargetValue(raw_.mix->load() / 100.0f);
    dryGain_.setCurrentAndTargetValue(1.0f - raw_.mix->load() / 100.0f);
    outGain_.setCurrentAndTargetValue(Decibels::decibelsToGain(raw_.out->load()));
    setLatencySamples(zerores::Engine::latencySamples());   // 0
}

void ZeroResProcessor::processBlock(AudioBuffer<float>& buffer, MidiBuffer&)
{
    ScopedNoDenormals noDenormals;
    engine_.setNonRealtime(isNonRealtime());
    engine_.setParams(readParams());
    // hosts may exceed the announced block size: process in chunks
    for (int start = 0; start < buffer.getNumSamples(); start += maxBlock_)
        processChunk(buffer, start, std::min(maxBlock_, buffer.getNumSamples() - start));
}

void ZeroResProcessor::processChunk(AudioBuffer<float>& buffer, int start, int n)
{
    const int nc = std::min(engineChannels_, getMainBusNumInputChannels());
    if (nc <= 0) return;
    const bool bypassed = bypassParam_->get();
    const bool delta = raw_.delta->load() > 0.5f;
    const float mix = raw_.mix->load() / 100.0f;
    // soft bypass: keep analysing so re-enabling is seamless
    wetGain_.setTargetValue(bypassed ? 0.0f : mix);
    dryGain_.setTargetValue(bypassed ? 1.0f : 1.0f - mix);
    outGain_.setTargetValue(bypassed ? 1.0f : Decibels::decibelsToGain(raw_.out->load()));

    for (int c = 0; c < nc; ++c) dry_.copyFrom(c, 0, buffer, c, start, n);

    float* io[2] = {};
    for (int c = 0; c < nc; ++c) io[c] = buffer.getWritePointer(c, start);

    // sidechain (bus 1) if enabled in the host and switched on
    const float* key[2] = {};
    int keyCh = 0;
    if (raw_.sidechain->load() > 0.5f && getBusCount(true) > 1) {
        auto* bus = getBus(true, 1);
        if (bus != nullptr && bus->isEnabled() && bus->getNumberOfChannels() > 0) {
            auto scBuf = bus->getBusBuffer(buffer);
            keyCh = std::min(2, scBuf.getNumChannels());
            for (int c = 0; c < keyCh; ++c) key[c] = scBuf.getReadPointer(c, start);
        }
    }
    engine_.process(io, nc, n, keyCh > 0 ? key : nullptr, keyCh);

    for (int s = 0; s < n; ++s) {
        const float w = wetGain_.getNextValue(), d = dryGain_.getNextValue(), g = outGain_.getNextValue();
        for (int c = 0; c < nc; ++c) {
            const float x = dry_.getSample(c, s);
            const float wet = io[c][s];
            float y = w * wet + d * x;
            if (delta && !bypassed) y = x - y;   // what is being removed
            io[c][s] = y * g;
        }
    }
}

bool ZeroResProcessor::isSidechainConnected() const
{
    if (getBusCount(true) < 2) return false;
    auto* bus = getBus(true, 1);
    return bus != nullptr && bus->isEnabled() && bus->getNumberOfChannels() > 0;
}

void ZeroResProcessor::applyPreset(int index)
{
    const auto& list = factoryPresets();
    if (index < 0 || index >= (int)list.size()) return;
    for (auto* param : getParameters())
        if (auto* rp = dynamic_cast<RangedAudioParameter*>(param))
            if (rp->getParameterID() != "bypass") {
                rp->beginChangeGesture();
                rp->setValueNotifyingHost(rp->getDefaultValue());
                rp->endChangeGesture();
            }
    for (const auto& [id, value] : list[(size_t)index].values)
        if (auto* rp = apvts.getParameter(id)) {
            rp->beginChangeGesture();
            rp->setValueNotifyingHost(rp->convertTo0to1(value));
            rp->endChangeGesture();
        }
    apvts.state.setProperty("preset", index, nullptr);
}

void ZeroResProcessor::selectAB(int slot)
{
    slot = jlimit(0, 1, slot);
    if (slot == abSlot_) return;
    abState_[abSlot_] = apvts.copyState();
    if (abState_[slot].isValid()) {
        // keep host bypass out of the comparison
        const bool bypassed = bypassParam_->get();
        apvts.replaceState(abState_[slot].createCopy());
        bypassParam_->setValueNotifyingHost(bypassed ? 1.0f : 0.0f);
    }
    abSlot_ = slot;
}

void ZeroResProcessor::copyABToOther()
{
    abState_[1 - abSlot_] = apvts.copyState();
}

AudioProcessorEditor* ZeroResProcessor::createEditor() { return new ZeroResEditor(*this); }

void ZeroResProcessor::getStateInformation(MemoryBlock& destData)
{
    auto state = apvts.copyState();
    state.setProperty("stateVersion", kStateVersion, nullptr);
    if (auto xml = state.createXml()) copyXmlToBinary(*xml, destData);
}

void ZeroResProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary(data, sizeInBytes))
        if (xml->hasTagName(apvts.state.getType())) {
            // future: migrate older stateVersion values here
            apvts.replaceState(ValueTree::fromXml(*xml));
        }
}

AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new ZeroResProcessor(); }
