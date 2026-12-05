#include "PluginEditor.h"

#include "Presets.h"

using namespace juce;
using namespace zrui;

ZeroResEditor::ZeroResEditor(ZeroResProcessor& p)
    : AudioProcessorEditor(p),
      proc(p),
      mode(p.apvts, "mode", {"Soft", "Hard"},
           "Soft: adaptive threshold, follows the source, level independent.\nHard: fixed threshold, reacts to level, stronger grab."),
      sidechain(p.apvts, "sidechain", "SC", "Use the external sidechain input (route a track to the plug-in's sidechain bus in your host)."),
      depth(p.apvts, "depth", "DEPTH", "Amount of resonance reduction."),
      detail(p.apvts, "detail", "DETAIL", "Low: broad, smooth cuts.  High: narrow, precise cuts."),
      attack(p.apvts, "attack", "ATTACK", "How fast reduction starts (frequency dependent, faster in the highs)."),
      release(p.apvts, "release", "RELEASE", "How fast reduction recovers."),
      graph(p),
      stereoMode(p.apvts, "midSide", {"L / R", "M / S"}, "Process left/right or mid/side."),
      link(p.apvts, "link", "Link", "100%: both channels share analysis and reduction. 0%: fully independent.", 44),
      tDetLo(p.apvts, "tiltDetailLo", "", "Detail below ~500 Hz (relative)."),
      tDetHi(p.apvts, "tiltDetailHi", "", "Detail above ~2 kHz (relative)."),
      tAtkLo(p.apvts, "tiltAttackLo", "", "Attack below ~500 Hz (+ = slower)."),
      tAtkHi(p.apvts, "tiltAttackHi", "", "Attack above ~2 kHz (+ = slower)."),
      tRelLo(p.apvts, "tiltReleaseLo", "", "Release below ~500 Hz (+ = slower)."),
      tRelHi(p.apvts, "tiltReleaseHi", "", "Release above ~2 kHz (+ = slower)."),
      maxCut(p.apvts, "maxCut", "Max cut", "Upper limit for the reduction at any frequency.", 60),
      bypass(p.apvts, "bypass", "BYPASS", "Bypass (keeps analysing for a seamless switch).", col::warn),
      delta(p.apvts, "delta", "DELTA", "Listen to what is being removed.", col::reduction),
      mix(p.apvts, "mix", "Mix", "Dry / wet mix.", 32),
      out(p.apvts, "out", "Out", "Output gain.", 32)
{
    setLookAndFeel(&lnf);

    title.setText("ZeroRes", dontSendNotification);
    title.setFont(font(20.0f, true));
    title.setColour(Label::textColourId, col::text);
    addAndMakeVisible(title);
    addAndMakeVisible(mode);

    const auto& list = factoryPresets();
    for (int i = 0; i < (int)list.size(); ++i) presets.addItem(list[(size_t)i].name, i + 1);
    presets.setSelectedId(proc.currentPreset() + 1, dontSendNotification);
    presets.setTooltip("Factory presets");
    presets.onChange = [this] { proc.applyPreset(presets.getSelectedId() - 1); };
    addAndMakeVisible(presets);

    for (auto* b : {&abA, &abB}) {
        b->setClickingTogglesState(false);
        addAndMakeVisible(b);
    }
    abA.setTooltip("Compare: setting A");
    abB.setTooltip("Compare: setting B");
    abA.onClick = [this] { proc.selectAB(0); refreshAB(); };
    abB.onClick = [this] { proc.selectAB(1); refreshAB(); };
    abCopy.setTooltip("Copy the current setting to the other slot");
    abCopy.onClick = [this] { proc.copyABToOther(); };
    addAndMakeVisible(abCopy);
    refreshAB();

    addAndMakeVisible(sidechain);
    scStatus.setFont(font(11.0f));
    addAndMakeVisible(scStatus);

    for (auto* k : {&depth, &detail, &attack, &release}) addAndMakeVisible(k);
    addAndMakeVisible(graph);

    range.addItemList({"6 dB", "12 dB", "18 dB", "30 dB"}, 1);
    range.setSelectedId(3, dontSendNotification);
    range.setTooltip("Reduction display range");
    range.onChange = [this] {
        const float r[] = {6.0f, 12.0f, 18.0f, 30.0f};
        graph.setDisplayRangeDb(r[range.getSelectedId() - 1]);
    };
    addAndMakeVisible(range);

    for (auto* c : std::initializer_list<Component*>{&secStereo, &secTilt, &secScale, &stereoMode, &link, &tDetLo,
                                                      &tDetHi, &tAtkLo, &tAtkHi, &tRelLo, &tRelHi, &maxCut})
        addAndMakeVisible(c);
    const char* names[] = {"detail", "attack", "release"};
    for (int i = 0; i < 3; ++i) {
        tiltLabels[i].setText(names[i], dontSendNotification);
        tiltLabels[i].setFont(font(12.0f));
        tiltLabels[i].setColour(Label::textColourId, col::dim);
        addAndMakeVisible(tiltLabels[i]);
    }

    for (auto* c : std::initializer_list<Component*>{&bypass, &delta, &mix, &out}) addAndMakeVisible(c);
    status.setFont(font(11.0f));
    status.setColour(Label::textColourId, col::dim);
    status.setJustificationType(Justification::centredRight);
    addAndMakeVisible(status);

    setResizable(true, true);
    setResizeLimits(860, 520, 1800, 1100);
    setSize(1000, 600);
    startTimerHz(5);
}

ZeroResEditor::~ZeroResEditor() { setLookAndFeel(nullptr); }

void ZeroResEditor::refreshAB()
{
    abA.setToggleState(proc.abSlot() == 0, dontSendNotification);
    abB.setToggleState(proc.abSlot() == 1, dontSendNotification);
    abCopy.setButtonText(proc.abSlot() == 0 ? "A>B" : "B>A");
}

void ZeroResEditor::timerCallback()
{
    const bool connected = proc.isSidechainConnected();
    const bool wanted = proc.apvts.getRawParameterValue("sidechain")->load() > 0.5f;
    scStatus.setText(wanted ? (connected ? "key: external" : "key: not routed") : "key: input", dontSendNotification);
    scStatus.setColour(Label::textColourId, wanted && !connected ? col::warn : col::dim);
    status.setText("latency 0 samples   |   active bands " + String(proc.engine().activeBands()), dontSendNotification);
    if (presets.getSelectedId() != proc.currentPreset() + 1)
        presets.setSelectedId(proc.currentPreset() + 1, dontSendNotification);
}

void ZeroResEditor::paint(Graphics& g)
{
    g.fillAll(col::bg);
    const auto r = getLocalBounds();
    g.setColour(col::panel.darker(0.25f));
    g.fillRect(r.withHeight(48));
    g.fillRect(r.withTop(r.getBottom() - 44));
    g.setColour(col::panelEdge);
    g.drawHorizontalLine(48, 0.0f, (float)getWidth());
    g.drawHorizontalLine(getHeight() - 44, 0.0f, (float)getWidth());
}

void ZeroResEditor::resized()
{
    auto r = getLocalBounds();

    // header
    auto h = r.removeFromTop(48).reduced(12, 9);
    title.setBounds(h.removeFromLeft(110));
    mode.setBounds(h.removeFromLeft(130));
    h.removeFromLeft(16);
    presets.setBounds(h.removeFromLeft(230));
    h.removeFromLeft(10);
    abA.setBounds(h.removeFromLeft(30));
    h.removeFromLeft(3);
    abB.setBounds(h.removeFromLeft(30));
    h.removeFromLeft(3);
    abCopy.setBounds(h.removeFromLeft(48));
    scStatus.setBounds(h.removeFromRight(110));
    sidechain.setBounds(h.removeFromRight(44));

    // footer
    auto f = r.removeFromBottom(44).reduced(12, 9);
    bypass.setBounds(f.removeFromLeft(80));
    f.removeFromLeft(6);
    delta.setBounds(f.removeFromLeft(70));
    f.removeFromLeft(18);
    mix.setBounds(f.removeFromLeft(190));
    f.removeFromLeft(14);
    out.setBounds(f.removeFromLeft(190));
    status.setBounds(f);

    r.reduce(10, 10);

    // left knobs
    auto left = r.removeFromLeft(170);
    const int bigH = jmin(190, left.getHeight() * 2 / 5);
    depth.setBounds(left.removeFromTop(bigH));
    left.removeFromTop(6);
    detail.setBounds(left.removeFromTop((left.getHeight() - 6) / 2).reduced(18, 0));
    left.removeFromTop(6);
    attack.setBounds(left.removeFromLeft(left.getWidth() / 2));
    release.setBounds(left);

    // right side panel
    r.removeFromLeft(10);
    auto side = r.removeFromRight(200);
    r.removeFromRight(10);
    auto row = [&side](int hgt) { auto x = side.removeFromTop(hgt); side.removeFromTop(6); return x; };
    secStereo.setBounds(row(16));
    stereoMode.setBounds(row(26));
    link.setBounds(row(22));
    side.removeFromTop(8);
    secTilt.setBounds(row(16));
    zrui::BarSlider* tilts[3][2] = {{&tDetLo, &tDetHi}, {&tAtkLo, &tAtkHi}, {&tRelLo, &tRelHi}};
    for (int i = 0; i < 3; ++i) {
        auto rr = row(22);
        tiltLabels[i].setBounds(rr.removeFromLeft(56));
        tilts[i][0]->setBounds(rr.removeFromLeft((rr.getWidth() - 4) / 2));
        rr.removeFromLeft(4);
        tilts[i][1]->setBounds(rr);
    }
    side.removeFromTop(8);
    secScale.setBounds(row(16));
    maxCut.setBounds(row(22));

    // graph
    range.setBounds(r.getRight() - 78, r.getBottom() - 42, 70, 20);
    graph.setBounds(r);
    range.toFront(false);
}
