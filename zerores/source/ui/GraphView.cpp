#include "GraphView.h"

#include "Theme.h"

using namespace juce;

namespace zrui {

namespace {
constexpr float kFMin = 20.0f, kFMax = 20000.0f, kSensRange = 24.0f;

String freqText(float f)
{
    return f >= 1000.0f ? String(f / 1000.0f, f >= 10000.0f ? 1 : 2) + " kHz" : String((int)std::round(f)) + " Hz";
}
}  // namespace

GraphView::GraphView(ZeroResProcessor& p) : proc(p)
{
    setOpaque(true);
    startTimerHz(30);
}

GraphView::~GraphView() { endDrag(); }

// ---------------------------------------------------------------- geometry

Rectangle<float> GraphView::plotArea() const { return getLocalBounds().toFloat().reduced(1.0f).withTrimmedBottom(16.0f); }

float GraphView::xForFreq(float f) const
{
    const auto a = plotArea();
    return a.getX() + a.getWidth() * std::log(f / kFMin) / std::log(kFMax / kFMin);
}

float GraphView::freqForX(float x) const
{
    const auto a = plotArea();
    return kFMin * std::pow(kFMax / kFMin, jlimit(0.0f, 1.0f, (x - a.getX()) / a.getWidth()));
}

float GraphView::zeroY() const
{
    const auto a = plotArea();
    return a.getY() + a.getHeight() * 0.40f;
}

float GraphView::yForSens(float db) const
{
    const auto a = plotArea();
    const float up = zeroY() - a.getY() - 10.0f;
    return zeroY() - jlimit(-kSensRange, kSensRange, db) / kSensRange * up;
}

float GraphView::sensForY(float y) const
{
    const auto a = plotArea();
    const float up = zeroY() - a.getY() - 10.0f;
    return jlimit(-kSensRange, kSensRange, (zeroY() - y) / up * kSensRange);
}

float GraphView::yForGr(float db) const
{
    const auto a = plotArea();
    return zeroY() + jlimit(0.0f, reductionRange, db) / reductionRange * (a.getBottom() - zeroY() - 4.0f);
}

float GraphView::yForSpec(float db) const
{
    const auto a = plotArea();
    return a.getBottom() - jlimit(0.0f, 1.0f, (db + 96.0f) / 96.0f) * a.getHeight();
}

Point<float> GraphView::handlePos(int id, const zerores::Params& p) const
{
    if (id == kLowCut) return {xForFreq(p.lowCut), zeroY()};
    if (id == kHighCut) return {xForFreq(p.highCut), zeroY()};
    const auto& n = p.nodes[(size_t)id];
    return {xForFreq(n.freq), yForSens(n.gainDb)};
}

int GraphView::hitTest(Point<float> pos) const
{
    const auto p = proc.readParams();
    int best = -1;
    float bestD = 11.0f;
    for (int id = 0; id <= kHighCut; ++id) {
        const auto h = handlePos(id, p);
        float d = h.getDistanceFrom(pos);
        if (id >= kLowCut) d = std::min(d, std::abs(h.x - pos.x) + std::max(0.0f, std::abs(h.y - pos.y) - 14.0f));
        if (d < bestD) { bestD = d; best = id; }
    }
    return best;
}

// ---------------------------------------------------------------- params

RangedAudioParameter* GraphView::param(const String& id) const { return proc.apvts.getParameter(id); }

void GraphView::setParam(const String& id, float realValue)
{
    if (auto* p = param(id)) p->setValueNotifyingHost(p->convertTo0to1(realValue));
}

void GraphView::beginDrag(int id)
{
    endDrag();
    dragging = id;
    if (id == kLowCut) dragIds = {"lowCut"};
    else if (id == kHighCut) dragIds = {"highCut"};
    else dragIds = {nodeId(id, "Freq"), nodeId(id, "Gain"), nodeId(id, "On")};
    for (auto& pid : dragIds)
        if (auto* p = param(pid)) p->beginChangeGesture();
}

void GraphView::endDrag()
{
    for (auto& pid : dragIds)
        if (auto* p = param(pid)) p->endChangeGesture();
    dragIds.clear();
    dragging = -1;
}

// ---------------------------------------------------------------- mouse

void GraphView::mouseMove(const MouseEvent& e)
{
    const int h = hitTest(e.position);
    if (h != hover) { hover = h; repaint(); }
    setMouseCursor(h < 0 ? MouseCursor::NormalCursor
                         : h >= kLowCut ? MouseCursor::LeftRightResizeCursor : MouseCursor::DraggingHandCursor);
}

void GraphView::mouseExit(const MouseEvent&) { hover = -1; repaint(); }

void GraphView::mouseDown(const MouseEvent& e)
{
    const int h = hitTest(e.position);
    selected = h;
    if (h >= 0 && h < kLowCut && e.mods.isPopupMenu()) { showNodeMenu(h); return; }
    if (h >= 0) beginDrag(h);
    repaint();
}

void GraphView::mouseDrag(const MouseEvent& e)
{
    if (dragging < 0) return;
    const float f = freqForX(e.position.x);
    if (dragging == kLowCut) setParam("lowCut", jlimit(20.0f, 2000.0f, f));
    else if (dragging == kHighCut) setParam("highCut", jlimit(1000.0f, 20000.0f, f));
    else {
        setParam(nodeId(dragging, "Freq"), f);
        setParam(nodeId(dragging, "Gain"), std::round(sensForY(e.position.y) * 10.0f) / 10.0f);
        if (!proc.readParams().nodes[(size_t)dragging].on) setParam(nodeId(dragging, "On"), 1.0f);
    }
    repaint();
}

void GraphView::mouseUp(const MouseEvent&) { endDrag(); }

void GraphView::mouseDoubleClick(const MouseEvent& e)
{
    const int h = hitTest(e.position);
    const auto p = proc.readParams();
    auto gesture = [this](const String& id, float v) {
        if (auto* pr = param(id)) { pr->beginChangeGesture(); pr->setValueNotifyingHost(pr->convertTo0to1(v)); pr->endChangeGesture(); }
    };
    if (h >= 0 && h < kLowCut) {
        gesture(nodeId(h, "On"), p.nodes[(size_t)h].on ? 0.0f : 1.0f);
    } else if (h < 0) {
        for (int n = 0; n < zerores::Params::kNodes; ++n)
            if (!p.nodes[(size_t)n].on) {
                gesture(nodeId(n, "Freq"), freqForX(e.position.x));
                gesture(nodeId(n, "Gain"), std::round(sensForY(e.position.y) * 10.0f) / 10.0f);
                gesture(nodeId(n, "On"), 1.0f);
                selected = n;
                break;
            }
    }
    repaint();
}

void GraphView::mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& w)
{
    const int h = hitTest(e.position);
    if (h < 0 || h >= kLowCut) return;
    if (auto* pr = param(nodeId(h, "Width"))) {
        const float cur = pr->convertFrom0to1(pr->getValue());
        const float next = jlimit(0.1f, 4.0f, cur * std::pow(1.15f, -w.deltaY * 4.0f));
        pr->beginChangeGesture();
        pr->setValueNotifyingHost(pr->convertTo0to1(next));
        pr->endChangeGesture();
    }
    selected = h;
    repaint();
}

void GraphView::showNodeMenu(int n)
{
    const auto p = proc.readParams();
    PopupMenu m;
    m.addItem(1, p.nodes[(size_t)n].on ? "Disable node" : "Enable node");
    m.addItem(2, "Reset node");
    m.showMenuAsync(PopupMenu::Options().withTargetComponent(this), [this, n, on = p.nodes[(size_t)n].on](int r) {
        auto gesture = [this](const String& id, float v) {
            if (auto* pr = param(id)) { pr->beginChangeGesture(); pr->setValueNotifyingHost(pr->convertTo0to1(v)); pr->endChangeGesture(); }
        };
        if (r == 1) gesture(nodeId(n, "On"), on ? 0.0f : 1.0f);
        if (r == 2)
            for (const char* w : {"Gain", "Width", "On"})
                if (auto* pr = param(nodeId(n, w))) {
                    pr->beginChangeGesture();
                    pr->setValueNotifyingHost(pr->getDefaultValue());
                    pr->endChangeGesture();
                }
        repaint();
    });
}

// ---------------------------------------------------------------- drawing

void GraphView::timerCallback()
{
    const auto& eng = proc.engine();
    const int n = eng.numFine();
    if ((int)gr.size() != n) {
        gr.assign((size_t)n, 0.0f);
        grPeak.assign((size_t)n, 0.0f);
        spec.assign((size_t)n, -120.0f);
    }
    eng.copyDisplayCurve(gr.data(), n);
    std::vector<float> s((size_t)n);
    eng.copyDisplaySpectrum(s.data(), n);
    for (size_t i = 0; i < (size_t)n; ++i) {
        grPeak[i] = std::max(gr[i], grPeak[i] - 0.25f);
        spec[i] = 0.6f * spec[i] + 0.4f * s[i];   // visual smoothing only
    }
    repaint();
}

void GraphView::paint(Graphics& g)
{
    const auto a = plotArea();
    g.fillAll(col::panel);
    const auto p = proc.readParams();

    // grid
    g.setFont(font(11.0f));
    for (float f : {50.f, 100.f, 200.f, 500.f, 1000.f, 2000.f, 5000.f, 10000.f, 20000.f}) {
        const float x = xForFreq(f);
        g.setColour(col::grid);
        g.drawVerticalLine((int)x, a.getY(), a.getBottom());
        g.setColour(col::dim);
        const String t = f >= 1000 ? String((int)(f / 1000)) + "k" : String((int)f);
        if (x > a.getRight() - 20) g.drawText(t, (int)a.getRight() - 42, (int)a.getBottom() + 1, 40, 14, Justification::right);
        else g.drawText(t, (int)x - 20, (int)a.getBottom() + 1, 40, 14, Justification::centred);
    }
    for (float db : {6.f, 12.f, 18.f}) {
        const float y = yForGr(db / 18.0f * reductionRange);
        g.setColour(col::grid);
        g.drawHorizontalLine((int)y, a.getX(), a.getRight());
    }

    const auto& ff = proc.engine().fineFreqs();
    const int n = std::min((int)ff.size(), (int)gr.size());

    // input spectrum
    if (n > 1) {
        Path sp;
        sp.startNewSubPath(xForFreq((float)ff[0]), a.getBottom());
        for (int i = 0; i < n; ++i) sp.lineTo(xForFreq((float)ff[(size_t)i]), yForSpec(spec[(size_t)i]));
        sp.lineTo(xForFreq((float)ff[(size_t)n - 1]), a.getBottom());
        sp.closeSubPath();
        g.setColour(Colours::white.withAlpha(0.05f));
        g.fillPath(sp);
    }

    // processing range shading
    g.setColour(Colours::black.withAlpha(0.22f));
    g.fillRect(Rectangle<float>(a.getX(), a.getY(), xForFreq(p.lowCut) - a.getX(), a.getHeight()));
    g.fillRect(Rectangle<float>(xForFreq(p.highCut), a.getY(), a.getRight() - xForFreq(p.highCut), a.getHeight()));

    // zero line
    g.setColour(col::panelEdge.brighter(0.2f));
    g.drawHorizontalLine((int)zeroY(), a.getX(), a.getRight());

    // live reduction
    if (n > 1) {
        Path rp, pk;
        rp.startNewSubPath(xForFreq((float)ff[0]), zeroY());
        pk.startNewSubPath(xForFreq((float)ff[0]), yForGr(grPeak[0]));
        for (int i = 0; i < n; ++i) {
            const float x = xForFreq((float)ff[(size_t)i]);
            rp.lineTo(x, yForGr(gr[(size_t)i]));
            pk.lineTo(x, yForGr(grPeak[(size_t)i]));
        }
        rp.lineTo(xForFreq((float)ff[(size_t)n - 1]), zeroY());
        rp.closeSubPath();
        g.setGradientFill(ColourGradient(col::reduction.withAlpha(0.55f), 0, zeroY(), col::reduction.withAlpha(0.15f), 0,
                                         a.getBottom(), false));
        g.fillPath(rp);
        g.setColour(col::reduction.withAlpha(0.5f));
        g.strokePath(pk, PathStrokeType(1.0f));
    }

    // sensitivity curve (total) and individual node contributions
    {
        Path total;
        const int steps = (int)a.getWidth() / 2;
        for (int i = 0; i <= steps; ++i) {
            const float x = a.getX() + a.getWidth() * (float)i / (float)steps;
            const float y = yForSens((float)zerores::Engine::depthCurveDb(p, freqForX(x)));
            if (i == 0) total.startNewSubPath(x, y); else total.lineTo(x, y);
        }
        for (int nd = 0; nd < zerores::Params::kNodes; ++nd) {
            if (!p.nodes[(size_t)nd].on || nd != selected) continue;
            zerores::Params one;
            one.lowCut = 1.0f; one.highCut = 1.0e6f;
            one.nodes[0] = p.nodes[(size_t)nd];
            Path part;
            for (int i = 0; i <= steps; ++i) {
                const float x = a.getX() + a.getWidth() * (float)i / (float)steps;
                const float y = yForSens((float)zerores::Engine::depthCurveDb(one, freqForX(x)));
                if (i == 0) part.startNewSubPath(x, y); else part.lineTo(x, y);
            }
            g.setColour(col::node(nd).withAlpha(0.45f));
            g.strokePath(part, PathStrokeType(1.0f));
        }
        g.setColour(col::accent);
        g.strokePath(total, PathStrokeType(2.0f));
    }

    // range handles
    for (int id : {(int)kLowCut, (int)kHighCut}) {
        const auto h = handlePos(id, p);
        const bool hot = hover == id || dragging == id;
        const auto r = Rectangle<float>(7.0f, 26.0f).withCentre(h);
        g.setColour(hot ? col::text : col::dim);
        g.fillRoundedRectangle(r, 3.5f);
    }
    // nodes
    for (int nd = 0; nd < zerores::Params::kNodes; ++nd) {
        const auto& node = p.nodes[(size_t)nd];
        const auto h = handlePos(nd, p);
        const bool hot = hover == nd || dragging == nd || selected == nd;
        const float r = hot ? 8.0f : 6.5f;
        if (node.on) {
            g.setColour(col::node(nd));
            g.fillEllipse(h.x - r, h.y - r, r * 2, r * 2);
            g.setColour(col::bg);
            g.drawEllipse(h.x - r, h.y - r, r * 2, r * 2, 1.5f);
        } else {
            g.setColour(col::node(nd).withAlpha(hot ? 0.8f : 0.35f));
            g.drawEllipse(h.x - r, h.y - r, r * 2, r * 2, 1.5f);
        }
    }

    // info line
    String info;
    const int show = dragging >= 0 ? dragging : hover >= 0 ? hover : selected;
    if (show == kLowCut) info = "Low cut  " + freqText(p.lowCut);
    else if (show == kHighCut) info = "High cut  " + freqText(p.highCut);
    else if (show >= 0) {
        const auto& node = p.nodes[(size_t)show];
        info = "Node " + String(show + 1) + (node.on ? "" : " (off)") + "   " + freqText(node.freq) + "   " +
               (node.gainDb >= 0 ? "+" : "") + String(node.gainDb, 1) + " dB   width " + String(node.widthOct, 2) + " oct";
    } else {
        info = "double-click: add node   drag: move   wheel: width   right-click: menu";
    }
    // reduction scale labels (drawn last so the spectrum does not cover them)
    g.setFont(font(10.5f));
    g.setColour(col::reduction.withAlpha(0.75f));
    for (float db : {6.f, 12.f, 18.f}) {
        const float y = yForGr(db / 18.0f * reductionRange);
        g.drawText("-" + String(db / 18.0f * reductionRange, 0) + " dB", (int)a.getX() + 6, (int)y - 13, 44, 12, Justification::left);
    }

    g.setFont(font(12.0f));
    g.setColour(show >= 0 ? col::text : col::dim);
    g.drawText(info, (int)a.getX() + 8, (int)a.getY() + 4, (int)a.getWidth() - 16, 16, Justification::left);
    g.setColour(col::accent);
    g.drawText("sensitivity", (int)a.getRight() - 170, (int)a.getY() + 4, 80, 16, Justification::right);
    g.setColour(col::reduction);
    g.drawText("reduction", (int)a.getRight() - 84, (int)a.getY() + 4, 76, 16, Justification::right);

    g.setColour(col::panelEdge);
    g.drawRect(getLocalBounds(), 1);
}

}  // namespace zrui
