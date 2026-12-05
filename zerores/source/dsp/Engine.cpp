#include "Engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#if !(defined(__GNUC__) || defined(__clang__)) && (defined(_M_X64) || defined(_M_AMD64))
#include <emmintrin.h>
#endif

namespace zerores {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFineStart = 50.0, kBandStart = 60.0;
constexpr int kFinePerOct = 24, kBandsPerOct = 12;
constexpr double kFitLambda = 0.02;
constexpr int kFitIterations = 2;
constexpr double kSnapDb = 0.1;           // smaller target cuts -> band idle (ramps are smooth)
constexpr double kSparseRel = 1e-4;       // drop fit-matrix entries below this * row max

inline double lerp(double a, double b, double t) { return a + (b - a) * t; }
inline double clamp(double x, double lo, double hi) { return std::min(hi, std::max(lo, x)); }

double interp(double x, std::initializer_list<double> xs, std::initializer_list<double> ys)
{
    auto xi = xs.begin(), yi = ys.begin();
    if (x <= *xi) return *yi;
    for (; xi + 1 != xs.end(); ++xi, ++yi) {
        if (x <= *(xi + 1)) return lerp(*yi, *(yi + 1), (x - *xi) / (*(xi + 1) - *xi));
    }
    return *yi;
}

// Detail knob -> internal values (geometric interpolation)
double envWidthOct(double d) { return std::pow(2.0, interp(d, {0, 10}, {1.0, -1.0})); }
double filterQ(double d) { return std::pow(2.0, interp(d, {0, 10}, {std::log2(2.5), std::log2(16.0)})); }
double detectAlpha(double d) { return interp(d, {0, 10}, {0.45, 0.8}); }

double shelfWeight(double f, double corner, bool low, double widthOct)
{
    const double x = std::log2(f / corner) / widthOct;
    const double s = 1.0 / (1.0 + std::exp(4.0 * x));
    return low ? s : 1.0 - s;
}

double tiltFactor(double f, double lo, double hi)
{
    return std::pow(4.0, lo * shelfWeight(f, 500.0, true, 0.6) + hi * shelfWeight(f, 2000.0, false, 0.6));
}

inline double softplus(double x, double k = 2.0)
{
    return k * std::log1p(std::exp(clamp(x / k, -50.0, 50.0)));
}

// cut in dB (>= 0) of a single TPT/bilinear bell at -1 dB, evaluated at f
double unitBellCut(double f, double fc, double q, double fs)
{
    const double w = std::tan(kPi * f / fs), wc = std::tan(kPi * fc / fs);
    const double A = std::pow(10.0, -1.0 / 40.0);
    const std::complex<double> s(0.0, w / wc);
    const auto num = s * s + s * (A / q) + 1.0;
    const auto den = s * s + s / (A * q) + 1.0;
    return -20.0 * std::log10(std::abs(num / den));
}

int nextPow2(int x)
{
    int n = 1;
    while (n < x) n <<= 1;
    return n;
}

// pack dense rows (rows x cols) into sparse contiguous ranges
void sparsify(const std::vector<double>& dense, int rows, int cols, std::vector<double>& data,
              std::vector<int>& start, std::vector<int>& len, std::vector<int>& off)
{
    data.clear();
    start.assign(rows, 0);
    len.assign(rows, 0);
    off.assign(rows, 0);
    for (int r = 0; r < rows; ++r) {
        const double* row = &dense[(size_t)r * cols];
        double mx = 0;
        for (int c = 0; c < cols; ++c) mx = std::max(mx, std::abs(row[c]));
        int a = 0, b = cols - 1;
        while (a < cols && std::abs(row[a]) <= kSparseRel * mx) ++a;
        while (b > a && std::abs(row[b]) <= kSparseRel * mx) --b;
        off[r] = (int)data.size();
        start[r] = a;
        len[r] = a < cols ? b - a + 1 : 0;
        for (int c = a; c < a + len[r]; ++c) data.push_back(row[c]);
    }
}

}  // namespace

Engine::Engine() = default;

Engine::~Engine()
{
    running_ = false;
    if (worker_.joinable()) worker_.join();
}

void Engine::prepare(double sampleRate, int numChannels)
{
    running_ = false;
    if (worker_.joinable()) worker_.join();

    fs_ = sampleRate;
    numCh_ = std::clamp(numChannels, 1, kMaxChannels);

    // analysis resolution is constant in time: ~43 ms window, ~5.3 ms hop
    fftN_ = std::max(nextPow2((int)std::lround(2048.0 * fs_ / 48000.0)), 1024);
    hop_ = fftN_ / 8;   // multiple of kSubBlock

    window_.resize(fftN_);
    winPow_ = 0.0;
    for (int i = 0; i < fftN_; ++i) {
        window_[i] = 0.5 - 0.5 * std::cos(2.0 * kPi * i / (fftN_ - 1));
        winPow_ += window_[i] * window_[i];
    }
    const int half = fftN_ / 2;
    bitrev_.resize(half);
    int bits = 0;
    while ((1 << bits) < half) ++bits;
    for (int i = 0; i < half; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
        bitrev_[i] = r;
    }
    twiddle_.resize(half / 2);
    for (int i = 0; i < half / 2; ++i) twiddle_[i] = std::polar(1.0, -2.0 * kPi * i / half);
    rtw_.resize(half + 1);
    for (int k = 0; k <= half; ++k) rtw_[k] = std::polar(1.0, -2.0 * kPi * k / fftN_);

    const double fTop = std::min(18000.0, fs_ * 0.45);
    bandFc_.clear();
    for (int b = 0;; ++b) {
        const double f = kBandStart * std::pow(2.0, (double)b / kBandsPerOct);
        if (f > fTop) break;
        bandFc_.push_back(f);
    }
    bandG_.resize(bandFc_.size());
    for (size_t b = 0; b < bandFc_.size(); ++b) bandG_[b] = std::tan(kPi * bandFc_[b] / fs_);

    fineFreq_.clear();
    for (int i = 0;; ++i) {
        const double f = kFineStart * std::pow(2.0, (double)i / kFinePerOct);
        if (f > fTop) break;
        fineFreq_.push_back(f);
    }
    const int nf = (int)fineFreq_.size(), nb = (int)bandFc_.size();

    // sparse triangular weights, >= 2.5 bins wide
    const double df = fs_ / fftN_;
    wStart_.assign(nf, 0);
    wCount_.assign(nf, 0);
    wOffset_.assign(nf, 0);
    wVal_.clear();
    for (int i = 0; i < nf; ++i) {
        const double c = fineFreq_[i];
        const double hw = std::max(c * (std::pow(2.0, 0.5 / kFinePerOct) - 1.0), 2.5 * df);
        const int k0 = std::max(0, (int)std::ceil((c - hw) / df));
        const int k1 = std::min(half, (int)std::floor((c + hw) / df));
        double sum = 0;
        wOffset_[i] = (int)wVal_.size();
        wStart_[i] = k0;
        for (int k = k0; k <= k1; ++k) {
            const double w = std::max(0.0, 1.0 - std::abs(k * df - c) / hw);
            wVal_.push_back(w);
            sum += w;
        }
        wCount_[i] = k1 - k0 + 1;
        if (sum <= 0) {
            wStart_[i] = (int)std::lround(c / df);
            wCount_[i] = 1;
            wVal_.resize(wOffset_[i]);
            wVal_.push_back(1.0);
        } else {
            for (int k = 0; k < wCount_[i]; ++k) wVal_[wOffset_[i] + k] /= sum;
        }
    }

    for (auto* v : {&ic1_, &ic2_, &c1_, &c2_, &c3_, &cm_, &d1_, &d2_, &d3_, &dm_}) v->assign((size_t)nb * 2, 0.0);
    uActive_.assign(nb, 0);
    uNum_ = 0;
    for (auto& c : ch_) {
        c.g.assign(nb, 0.0);
        for (auto* v : {&c.a0, &c.a1, &c.next}) v->assign(nb, 1.0);
        c.active.assign(nb, 0);
        c.numActive = 0;
        c.hist.assign(fftN_, 0.0f);
        c.keyHist.assign(fftN_, 0.0f);
        c.frame.assign(fftN_, 0.0);
        c.spec.assign(half + 1, {});
        c.powState.assign(nf, -1.0);
        for (auto* v : {&c.promState, &c.grState, &c.L, &c.sg}) v->assign(nf, 0.0);
    }
    fbuf_.assign(half, {});
    E_.assign(nf, 0.0);
    tmp_.assign(nf + 256, 0.0);
    r_.assign(nf, 0.0);
    display_ = std::vector<std::atomic<float>>(nf);
    displaySpec_ = std::vector<std::atomic<float>>(nf);
    for (auto& d : display_) d.store(0.0f);
    for (auto& d : displaySpec_) d.store(-120.0f);

    // stage plan: spectra, levels, envelopes, fit init, fit iterations
    numStages_ = numCh_ + 1 + numCh_ + numCh_ + kFitIterations * numCh_;

    computeFit(fits_[0], p_.detail, p_.tiltDetailLo, p_.tiltDetailHi);
    fits_[1] = fits_[0];
    fits_[2] = fits_[0];
    front_ = 0;
    middle_ = 1;
    back_ = 2;
    reqDetail_ = p_.detail;
    reqTLo_ = p_.tiltDetailLo;
    reqTHi_ = p_.tiltDetailHi;
    reqSeq_ = 0;
    doneSeq_ = 0;
    derivedValid_ = false;
    reset();

    running_ = true;
    worker_ = std::thread([this] { workerLoop(); });
}

void Engine::reset()
{
    for (auto* v : {&ic1_, &ic2_, &c1_, &c2_, &c3_, &cm_, &d1_, &d2_, &d3_, &dm_}) std::fill(v->begin(), v->end(), 0.0);
    uNum_ = 0;
    for (auto& c : ch_) {
        std::fill(c.g.begin(), c.g.end(), 0.0);
        for (auto* v : {&c.a0, &c.a1, &c.next}) std::fill(v->begin(), v->end(), 1.0);
        c.numActive = 0;
        std::fill(c.hist.begin(), c.hist.end(), 0.0f);
        std::fill(c.keyHist.begin(), c.keyHist.end(), 0.0f);
        std::fill(c.powState.begin(), c.powState.end(), -1.0);
        for (auto* v : {&c.promState, &c.grState, &c.L, &c.sg}) std::fill(v->begin(), v->end(), 0.0);
    }
    histPos_ = 0;
    hopPos_ = 0;
    stage_ = 0;
    analysisPending_ = false;
}

// --------------------------------------------------------------------------
// Fit matrix (worker thread / prepare)
// --------------------------------------------------------------------------

void Engine::computeFit(FitData& fd, float detail, float tLo, float tHi) const
{
    const int nf = (int)fineFreq_.size(), nb = (int)bandFc_.size();
    fd.q.resize(nb);
    for (int b = 0; b < nb; ++b) {
        const double d = clamp(detail * tiltFactor(bandFc_[b], tLo, tHi), 0.0, 10.0);
        fd.q[b] = filterQ(d);
    }
    std::vector<double> S((size_t)nf * nb);
    for (int f = 0; f < nf; ++f)
        for (int b = 0; b < nb; ++b) S[(size_t)f * nb + b] = unitBellCut(fineFreq_[f], bandFc_[b], fd.q[b], fs_);

    // A = S^T S + lambda I  (nb x nb), Cholesky, then M = A^-1 S^T
    std::vector<double> A((size_t)nb * nb, 0.0);
    for (int i = 0; i < nb; ++i)
        for (int j = 0; j <= i; ++j) {
            double s = 0;
            for (int f = 0; f < nf; ++f) s += S[(size_t)f * nb + i] * S[(size_t)f * nb + j];
            A[(size_t)i * nb + j] = A[(size_t)j * nb + i] = s + (i == j ? kFitLambda : 0.0);
        }
    for (int j = 0; j < nb; ++j) {
        double s = A[(size_t)j * nb + j];
        for (int k = 0; k < j; ++k) s -= A[(size_t)j * nb + k] * A[(size_t)j * nb + k];
        const double d = std::sqrt(std::max(s, 1e-12));
        A[(size_t)j * nb + j] = d;
        for (int i = j + 1; i < nb; ++i) {
            double t = A[(size_t)i * nb + j];
            for (int k = 0; k < j; ++k) t -= A[(size_t)i * nb + k] * A[(size_t)j * nb + k];
            A[(size_t)i * nb + j] = t / d;
        }
    }
    std::vector<double> M((size_t)nb * nf, 0.0), y(nb);
    for (int f = 0; f < nf; ++f) {
        for (int i = 0; i < nb; ++i) {
            double t = S[(size_t)f * nb + i];
            for (int k = 0; k < i; ++k) t -= A[(size_t)i * nb + k] * y[k];
            y[i] = t / A[(size_t)i * nb + i];
        }
        for (int i = nb - 1; i >= 0; --i) {
            double t = y[i];
            for (int k = i + 1; k < nb; ++k) t -= A[(size_t)k * nb + i] * M[(size_t)k * nf + f];
            M[(size_t)i * nf + f] = t / A[(size_t)i * nb + i];
        }
    }
    sparsify(S, nf, nb, fd.S, fd.sStart, fd.sLen, fd.sOff);
    sparsify(M, nb, nf, fd.M, fd.mStart, fd.mLen, fd.mOff);
    fd.detail = detail;
    fd.tLo = tLo;
    fd.tHi = tHi;
}

void Engine::workerLoop()
{
    uint32_t seen = 0;
    while (running_.load()) {
        const uint32_t seq = reqSeq_.load();
        if (seq != seen) {
            seen = seq;
            computeFit(fits_[back_], reqDetail_.load(), reqTLo_.load(), reqTHi_.load());
            back_ = middle_.exchange(back_ | kNewBit) & ~kNewBit;
            doneSeq_ = seq;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

bool Engine::fitPending() const { return doneSeq_.load() != reqSeq_.load() || (middle_.load() & kNewBit); }

void Engine::acquireFit()
{
    if (middle_.load(std::memory_order_acquire) & kNewBit)
        front_ = middle_.exchange(front_) & ~kNewBit;
    if (nonRealtime_) {
        // deterministic: the fit in use must match the current parameters now
        auto& f = fits_[front_];
        if (f.detail != p_.detail || f.tLo != p_.tiltDetailLo || f.tHi != p_.tiltDetailHi)
            computeFit(f, p_.detail, p_.tiltDetailLo, p_.tiltDetailHi);
    }
}

// --------------------------------------------------------------------------
// Parameters (audio thread)
// --------------------------------------------------------------------------

void Engine::setParams(const Params& p)
{
    const bool fitChanged = p.detail != p_.detail || p.tiltDetailLo != p_.tiltDetailLo ||
                            p.tiltDetailHi != p_.tiltDetailHi;
    p_ = p;
    if (fitChanged && !nonRealtime_) {   // offline: refit at the next hop boundary
        reqDetail_ = p.detail;
        reqTLo_ = p.tiltDetailLo;
        reqTHi_ = p.tiltDetailHi;
        reqSeq_.fetch_add(1);
    }
}

void Engine::updateDerived()
{
    const Params& p = p_;
    const Params& o = derivedFor_;
    if (derivedValid_ && p.attack == o.attack && p.release == o.release &&
        p.tiltAttackLo == o.tiltAttackLo && p.tiltAttackHi == o.tiltAttackHi &&
        p.tiltReleaseLo == o.tiltReleaseLo && p.tiltReleaseHi == o.tiltReleaseHi &&
        p.lowCut == o.lowCut && p.highCut == o.highCut && p.nodes == o.nodes)
        return;

    const int nf = (int)fineFreq_.size();
    aAtk_.resize(nf);
    aRel_.resize(nf);
    weight_.resize(nf);
    const double atkMs = 0.5 * std::pow(2.0, 0.8 * p.attack);
    const double relMs = 5.0 * std::pow(2.0, 0.65 * p.release);
    const double hopS = (double)hop_ / fs_;
    for (int i = 0; i < nf; ++i) {
        const double f = fineFreq_[i];
        const double ffac = clamp(std::pow(f / 1000.0, -0.25), 0.5, 2.0);   // faster at HF
        const double atk = atkMs * ffac * tiltFactor(f, p.tiltAttackLo, p.tiltAttackHi);
        const double rel = relMs * ffac * tiltFactor(f, p.tiltReleaseLo, p.tiltReleaseHi);
        aAtk_[i] = std::exp(-hopS / (atk / 1000.0));
        aRel_[i] = std::exp(-hopS / (rel / 1000.0));
        weight_[i] = std::pow(10.0, depthCurveDb(p, f) / 20.0);
    }
    derivedFor_ = p;
    derivedValid_ = true;
}

double Engine::depthCurveDb(const Params& p, double f)
{
    double wdb = 0;
    for (const auto& n : p.nodes) {
        if (!n.on) continue;
        const double z = std::log2(f / n.freq) / (std::max(0.05f, n.widthOct) / 2.355);
        wdb += n.gainDb * std::exp(-0.5 * z * z);
    }
    const double range = shelfWeight(f, p.lowCut, false, 0.3) * shelfWeight(f, p.highCut, true, 0.3);
    return wdb + 20.0 * std::log10(std::max(range, 1e-6));
}

// --------------------------------------------------------------------------
// Real FFT (N real -> N/2+1 bins via one N/2 complex FFT)
// --------------------------------------------------------------------------

void Engine::realFft(const std::vector<double>& in, std::vector<std::complex<double>>& out)
{
    const int h = fftN_ / 2;
    for (int i = 0; i < h; ++i) fbuf_[bitrev_[i]] = {in[2 * i], in[2 * i + 1]};
    for (int len = 2; len <= h; len <<= 1) {
        const int hl = len >> 1, step = h / len;
        for (int i = 0; i < h; i += len)
            for (int j = 0; j < hl; ++j) {
                const auto t = fbuf_[i + j + hl] * twiddle_[j * step];
                fbuf_[i + j + hl] = fbuf_[i + j] - t;
                fbuf_[i + j] += t;
            }
    }
    const std::complex<double> mi(0.0, -0.5);
    for (int k = 0; k <= h; ++k) {
        const auto zk = fbuf_[k % h];
        const auto zc = std::conj(fbuf_[(h - k) % h]);
        out[k] = 0.5 * (zk + zc) + mi * rtw_[k] * (zk - zc);
    }
}

// --------------------------------------------------------------------------
// Analysis, split into stages (audio thread)
// --------------------------------------------------------------------------

void Engine::beginAnalysis()
{
    useKeyFrame_ = useKey_;
    for (int c = 0; c < numCh_; ++c) {
        auto& ch = ch_[c];
        const auto& h = useKeyFrame_ ? ch.keyHist : ch.hist;
        for (int i = 0; i < fftN_; ++i) ch.frame[i] = h[(histPos_ + i) % fftN_] * window_[i];
    }
    stage_ = 0;
    analysisPending_ = true;
}

void Engine::finishAnalysis()
{
    while (analysisPending_) runStage(stage_++);
}

void Engine::runStage(int stage)
{
    const FitData& fit = fits_[front_];
    const Params& p = p_;
    const int nf = (int)fineFreq_.size(), nb = (int)bandFc_.size();
    const int n = numCh_;
    int s = stage;

    if (s < n) {   // ---- spectrum -> fine-grid power (short averaging)
        auto& ch = ch_[s];
        realFft(ch.frame, ch.spec);
        for (int i = 0; i < nf; ++i) {
            double acc = 0;
            const double* w = &wVal_[wOffset_[i]];
            const std::complex<double>* sp = &ch.spec[wStart_[i]];
            for (int k = 0; k < wCount_[i]; ++k) acc += std::norm(sp[k]) * w[k];
            acc *= 2.0 / winPow_;
            ch.powState[i] = ch.powState[i] < 0 ? acc : 0.7 * ch.powState[i] + 0.3 * acc;
        }
        return;
    }
    s -= n;
    if (s == 0) {   // ---- stereo link + levels
        updateDerived();
        for (int c = 0; c < n; ++c)
            for (int i = 0; i < nf; ++i) {
                double v = ch_[c].powState[i];
                if (n > 1) v = p.link * 0.5 * (ch_[0].powState[i] + ch_[1].powState[i]) + (1.0 - p.link) * v;
                ch_[c].L[i] = 10.0 * std::log10(v + 1e-20);
            }
        for (int i = 0; i < nf; ++i) displaySpec_[i].store((float)ch_[0].L[i], std::memory_order_relaxed);
        return;
    }
    s -= 1;
    if (s < n) {   // ---- envelope, prominence, desired cut, attack/release
        auto& ch = ch_[s];
        const auto& L = ch.L;
        const int wPts = std::max(3, (int)std::lround(envWidthOct(p.detail) * kFinePerOct) | 1);
        const int halfW = wPts / 2, rank = (int)(wPts * 0.35);
        const int uSize = std::max(3, (wPts / 2) | 1), uHalf = uSize / 2;
        const bool soft = p.mode == Params::Mode::Soft;
        const double al = soft ? detectAlpha(p.detail) : 0.4;
        const double thr = interp(p.depth, {0, 10}, {10.0, 1.0});
        const double strength = interp(p.depth, {0, 5, 10}, {0.2, 0.75, 1.0});
        const double T = interp(p.depth, {0, 10}, {-10.0, -70.0});
        const double spThr = softplus(-thr), sp20 = softplus(-20.0);
        // sliding-window percentile: keep the window sorted, O(w) per step
        double* win = tmp_.data();
        for (int k = -halfW; k <= halfW; ++k) win[k + halfW] = L[std::clamp(k, 0, nf - 1)];
        std::sort(win, win + wPts);
        for (int i = 0; i < nf; ++i) {
            r_[i] = win[rank];
            if (i + 1 == nf) break;
            const double out = L[std::clamp(i - halfW, 0, nf - 1)];
            const double in = L[std::clamp(i + 1 + halfW, 0, nf - 1)];
            int pos = (int)(std::lower_bound(win, win + wPts, out) - win);
            // replace `out` by `in` and restore order by shifting
            win[pos] = in;
            while (pos > 0 && win[pos - 1] > win[pos]) { std::swap(win[pos - 1], win[pos]); --pos; }
            while (pos + 1 < wPts && win[pos + 1] < win[pos]) { std::swap(win[pos + 1], win[pos]); ++pos; }
        }
        double run = 0;   // box filter with clamped edges
        for (int k = -uHalf; k <= uHalf; ++k) run += r_[std::clamp(k, 0, nf - 1)];
        for (int i = 0; i < nf; ++i) {
            E_[i] = run / uSize;
            run += r_[std::clamp(i + uHalf + 1, 0, nf - 1)] - r_[std::clamp(i - uHalf, 0, nf - 1)];
        }
        for (int i = 0; i < nf; ++i) {
            const double prom = L[i] - E_[i];
            const double a = prom > ch.promState[i] ? al * 0.6 : al;
            ch.promState[i] = a * ch.promState[i] + (1.0 - a) * prom;
            const double ps = ch.promState[i];
            double d;
            if (soft) {
                d = strength * std::max(softplus(ps - thr) - spThr, 0.0);
            } else {
                const double reson = clamp(ps / 6.0, 0.0, 1.0);
                d = 0.6 * std::max(softplus(L[i] - T) - sp20, 0.0) * reson;
            }
            d *= clamp((L[i] - p.noiseFloorDb) / 10.0, 0.0, 1.0);
            d = std::min(d * weight_[i], (double)p.maxCutDb);
            const double ar = d > ch.grState[i] ? aAtk_[i] : aRel_[i];
            ch.grState[i] = ar * ch.grState[i] + (1.0 - ar) * d;
        }
        if (s == 0)
            for (int i = 0; i < nf; ++i) display_[i].store((float)ch.grState[i], std::memory_order_relaxed);
        return;
    }
    s -= n;
    if (s < n) {   // ---- fit: initial estimate g = clip(M D)
        auto& ch = ch_[s];
        double mx = 0;
        for (double v : ch.grState) mx = std::max(mx, v);
        if (mx < 0.005) {
            std::fill(ch.g.begin(), ch.g.end(), 0.0);
        } else {
            for (int b = 0; b < nb; ++b) {
                double acc = 0;
                const double* m = &fit.M[fit.mOff[b]];
                const double* dd = &ch.grState[fit.mStart[b]];
                for (int k = 0; k < fit.mLen[b]; ++k) acc += m[k] * dd[k];
                ch.g[b] = clamp(acc, 0.0, p.maxCutDb);
            }
        }
        if (kFitIterations == 0) {
            for (int b = 0; b < nb; ++b) ch.next[b] = ch.g[b] < kSnapDb ? 1.0 : std::pow(10.0, -ch.g[b] / 40.0);
        }
        if (s == n - 1 && kFitIterations == 0) analysisPending_ = false;
        return;
    }
    s -= n;
    {   // ---- fit iteration (projected correction), last one sets targets
        const int it = s / n, c = s % n;
        auto& ch = ch_[c];
        bool any = false;
        for (int b = 0; b < nb && !any; ++b) any = ch.g[b] > 0.0;
        if (any) {
            for (int f = 0; f < nf; ++f) {
                double acc = 0;
                const double* sr = &fit.S[fit.sOff[f]];
                const double* gg = &ch.g[fit.sStart[f]];
                for (int k = 0; k < fit.sLen[f]; ++k) acc += sr[k] * gg[k];
                ch.sg[f] = ch.grState[f] - acc;
            }
            for (int b = 0; b < nb; ++b) {
                double acc = 0;
                const double* m = &fit.M[fit.mOff[b]];
                const double* rr = &ch.sg[fit.mStart[b]];
                for (int k = 0; k < fit.mLen[b]; ++k) acc += m[k] * rr[k];
                ch.g[b] = clamp(ch.g[b] + acc, 0.0, p.maxCutDb);
            }
        }
        if (it == kFitIterations - 1) {
            for (int b = 0; b < nb; ++b)
                ch.next[b] = ch.g[b] < kSnapDb ? 1.0 : std::pow(10.0, -ch.g[b] / 40.0);
            if (c == n - 1) analysisPending_ = false;
        }
    }
}

void Engine::applyTargets()
{
    const int nb = (int)bandFc_.size();
    for (int c = 0; c < numCh_; ++c) {
        auto& ch = ch_[c];
        ch.numActive = 0;
        for (int b = 0; b < nb; ++b) {
            ch.a0[b] = ch.a1[b];
            ch.a1[b] = ch.next[b];
            if (ch.a0[b] < 1.0 || ch.a1[b] < 1.0) {
                ch.active[ch.numActive++] = b;
            } else {
                // idle band: contributes nothing; restart from rest when needed
                ic1_[2 * b + c] = 0.0;
                ic2_[2 * b + c] = 0.0;
            }
        }
    }
    uNum_ = 0;
    for (int b = 0; b < nb; ++b) {
        bool on = false;
        for (int c = 0; c < numCh_; ++c) on |= ch_[c].a0[b] < 1.0 || ch_[c].a1[b] < 1.0;
        if (on) uActive_[uNum_++] = b;
    }
    activeDisplay_.store(numCh_ == 2 ? uNum_ : ch_[0].numActive, std::memory_order_relaxed);
}

void Engine::computeCoeffs(int c, int hopPos)
{
    auto& ch = ch_[c];
    const double* q = fits_[front_].q.data();
    const double tS = (double)(hopPos + 1) / hop_, tE = (double)(hopPos + kSubBlock) / hop_;
    const double inv = 1.0 / (kSubBlock - 1);
    // stereo uses the union list (a band idle in this channel gets m = 0)
    const int* list = numCh_ == 2 ? uActive_.data() : ch.active.data();
    const int num = numCh_ == 2 ? uNum_ : ch.numActive;
    for (int i = 0; i < num; ++i) {
        const int b = list[i];
        const double g = bandG_[b];
        auto coef = [&](double t, double& a1, double& a2, double& a3, double& m) {
            const double A = ch.a0[b] + (ch.a1[b] - ch.a0[b]) * t;
            const double k = 1.0 / (q[b] * A);
            a1 = 1.0 / (1.0 + g * (g + k));
            a2 = g * a1;
            a3 = g * a2;
            m = k * (A * A - 1.0);
        };
        double s1, s2, s3, sm, e1, e2, e3, em;
        coef(tS, s1, s2, s3, sm);
        coef(tE, e1, e2, e3, em);
        const size_t j = 2 * (size_t)b + c;
        c1_[j] = s1; c2_[j] = s2; c3_[j] = s3; cm_[j] = sm;
        d1_[j] = (e1 - s1) * inv; d2_[j] = (e2 - s2) * inv;
        d3_[j] = (e3 - s3) * inv; dm_[j] = (em - sm) * inv;
    }
}

void Engine::cascadeMono(float* x, int n)
{
    const auto& ch = ch_[0];
    const int na = ch.numActive;
    if (na == 0) return;   // nothing to cut: output = input
    const int* act = ch.active.data();
    for (int s = 0; s < n; ++s) {
        double v = x[s];
        for (int j = 0; j < na; ++j) {
            const size_t k = 2 * (size_t)act[j];
            const double v3 = v - ic2_[k];
            const double v1 = c1_[k] * ic1_[k] + c2_[k] * v3;
            const double v2 = ic2_[k] + c2_[k] * ic1_[k] + c3_[k] * v3;
            ic1_[k] = 2.0 * v1 - ic1_[k];
            ic2_[k] = 2.0 * v2 - ic2_[k];
            v += cm_[k] * v1;
            c1_[k] += d1_[k]; c2_[k] += d2_[k]; c3_[k] += d3_[k]; cm_[k] += dm_[k];
        }
        x[s] = (float)v;
    }
}

void Engine::cascadeStereo(float* xl, float* xr, int n)
{
    const int na = uNum_;
    if (na == 0) return;
    const int* act = uActive_.data();
#if defined(__GNUC__) || defined(__clang__)
    typedef double v2d __attribute__((vector_size(16)));
    v2d* I1 = reinterpret_cast<v2d*>(ic1_.data());
    v2d* I2 = reinterpret_cast<v2d*>(ic2_.data());
    v2d* C1 = reinterpret_cast<v2d*>(c1_.data());
    v2d* C2 = reinterpret_cast<v2d*>(c2_.data());
    v2d* C3 = reinterpret_cast<v2d*>(c3_.data());
    v2d* CM = reinterpret_cast<v2d*>(cm_.data());
    const v2d* D1 = reinterpret_cast<const v2d*>(d1_.data());
    const v2d* D2 = reinterpret_cast<const v2d*>(d2_.data());
    const v2d* D3 = reinterpret_cast<const v2d*>(d3_.data());
    const v2d* DM = reinterpret_cast<const v2d*>(dm_.data());
    const v2d two = {2.0, 2.0};
    for (int s = 0; s < n; ++s) {
        v2d v = {(double)xl[s], (double)xr[s]};
        for (int j = 0; j < na; ++j) {
            const int b = act[j];
            const v2d v3 = v - I2[b];
            const v2d v1 = C1[b] * I1[b] + C2[b] * v3;
            const v2d vv2 = I2[b] + C2[b] * I1[b] + C3[b] * v3;
            I1[b] = two * v1 - I1[b];
            I2[b] = two * vv2 - I2[b];
            v += CM[b] * v1;
            C1[b] += D1[b]; C2[b] += D2[b]; C3[b] += D3[b]; CM[b] += DM[b];
        }
        xl[s] = (float)v[0];
        xr[s] = (float)v[1];
    }
#elif defined(_M_X64) || defined(_M_AMD64)
    double* I1 = ic1_.data(); double* I2 = ic2_.data();
    double* C1 = c1_.data(); double* C2 = c2_.data(); double* C3 = c3_.data(); double* CM = cm_.data();
    const double* D1 = d1_.data(); const double* D2 = d2_.data(); const double* D3 = d3_.data(); const double* DM = dm_.data();
    const __m128d two = _mm_set1_pd(2.0);
    for (int s = 0; s < n; ++s) {
        __m128d v = _mm_set_pd((double)xr[s], (double)xl[s]);
        for (int j = 0; j < na; ++j) {
            const size_t k = 2 * (size_t)act[j];
            const __m128d i1 = _mm_load_pd(I1 + k), i2 = _mm_load_pd(I2 + k);
            const __m128d c1 = _mm_load_pd(C1 + k), c2 = _mm_load_pd(C2 + k), c3 = _mm_load_pd(C3 + k), cm = _mm_load_pd(CM + k);
            const __m128d v3 = _mm_sub_pd(v, i2);
            const __m128d v1 = _mm_add_pd(_mm_mul_pd(c1, i1), _mm_mul_pd(c2, v3));
            const __m128d vv2 = _mm_add_pd(i2, _mm_add_pd(_mm_mul_pd(c2, i1), _mm_mul_pd(c3, v3)));
            _mm_store_pd(I1 + k, _mm_sub_pd(_mm_mul_pd(two, v1), i1));
            _mm_store_pd(I2 + k, _mm_sub_pd(_mm_mul_pd(two, vv2), i2));
            v = _mm_add_pd(v, _mm_mul_pd(cm, v1));
            _mm_store_pd(C1 + k, _mm_add_pd(c1, _mm_load_pd(D1 + k)));
            _mm_store_pd(C2 + k, _mm_add_pd(c2, _mm_load_pd(D2 + k)));
            _mm_store_pd(C3 + k, _mm_add_pd(c3, _mm_load_pd(D3 + k)));
            _mm_store_pd(CM + k, _mm_add_pd(cm, _mm_load_pd(DM + k)));
        }
        alignas(16) double o[2];
        _mm_store_pd(o, v);
        xl[s] = (float)o[0];
        xr[s] = (float)o[1];
    }
#else
    for (int s = 0; s < n; ++s) {
        double v[2] = {xl[s], xr[s]};
        for (int j = 0; j < na; ++j)
            for (int c = 0; c < 2; ++c) {
                const size_t k = 2 * (size_t)act[j] + c;
                const double v3 = v[c] - ic2_[k];
                const double v1 = c1_[k] * ic1_[k] + c2_[k] * v3;
                const double v2 = ic2_[k] + c2_[k] * ic1_[k] + c3_[k] * v3;
                ic1_[k] = 2.0 * v1 - ic1_[k];
                ic2_[k] = 2.0 * v2 - ic2_[k];
                v[c] += cm_[k] * v1;
                c1_[k] += d1_[k]; c2_[k] += d2_[k]; c3_[k] += d3_[k]; cm_[k] += dm_[k];
            }
        xl[s] = (float)v[0];
        xr[s] = (float)v[1];
    }
#endif
}

void Engine::copyDisplayCurve(float* dst, int n) const
{
    const int m = std::min(n, (int)display_.size());
    for (int i = 0; i < m; ++i) dst[i] = display_[i].load(std::memory_order_relaxed);
}

void Engine::copyDisplaySpectrum(float* dst, int n) const
{
    const int m = std::min(n, (int)displaySpec_.size());
    for (int i = 0; i < m; ++i) dst[i] = displaySpec_[i].load(std::memory_order_relaxed);
}

// --------------------------------------------------------------------------
// Audio path
// --------------------------------------------------------------------------

void Engine::process(float* const* io, int numChannels, int numSamples, const float* const* key,
                     int keyChannels)
{
    const int nc = std::min(numChannels, numCh_);
    useKey_ = key != nullptr && keyChannels > 0;
    const bool ms = p_.midSide && nc == 2;

    int i = 0;
    while (i < numSamples) {
        // sub-block start: hop boundary work, one analysis stage, coefficients
        if (hopPos_ % kSubBlock == 0) {
            if (hopPos_ == 0) {
                finishAnalysis();   // normally already complete
                applyTargets();
                acquireFit();
                beginAnalysis();
            }
            // spread the analysis stages evenly over the hop's sub-blocks
            const int sub = hopPos_ / kSubBlock, subs = hop_ / kSubBlock;
            while (analysisPending_ && stage_ * subs <= sub * numStages_) runStage(stage_++);
            for (int c = 0; c < nc; ++c) computeCoeffs(c, hopPos_);
        }
        const int take = std::min(kSubBlock - hopPos_ % kSubBlock, numSamples - i);

        if (ms) {
            for (int s = i; s < i + take; ++s) {
                const float l = io[0][s], r = io[1][s];
                io[0][s] = 0.5f * (l + r);
                io[1][s] = 0.5f * (l - r);
            }
        }
        for (int c = 0; c < nc; ++c) {
            auto& ch = ch_[c];
            float* x = io[c] + i;
            for (int s = 0; s < take; ++s) ch.hist[(histPos_ + s) % fftN_] = x[s];
            if (useKey_) {
                if (ms && keyChannels >= 2) {
                    const float* k0 = key[0] + i;
                    const float* k1 = key[1] + i;
                    for (int s = 0; s < take; ++s)
                        ch.keyHist[(histPos_ + s) % fftN_] = c == 0 ? 0.5f * (k0[s] + k1[s]) : 0.5f * (k0[s] - k1[s]);
                } else {
                    const float* k = key[std::min(c, keyChannels - 1)] + i;
                    for (int s = 0; s < take; ++s) ch.keyHist[(histPos_ + s) % fftN_] = k[s];
                }
            }
        }
        if (nc == 2) cascadeStereo(io[0] + i, io[1] + i, take);
        else cascadeMono(io[0] + i, take);
        if (ms) {
            for (int s = i; s < i + take; ++s) {
                const float m = io[0][s], sd = io[1][s];
                io[0][s] = m + sd;
                io[1][s] = m - sd;
            }
        }
        histPos_ = (histPos_ + take) % fftN_;
        hopPos_ += take;
        if (hopPos_ >= hop_) hopPos_ = 0;
        i += take;
    }
}

}  // namespace zerores
