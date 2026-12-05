#include "Engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace zerores {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFineStart = 50.0, kBandStart = 60.0;
constexpr int kFinePerOct = 24, kBandsPerOct = 12;
constexpr double kFitLambda = 0.02;
constexpr int kFitIterations = 3;

inline double lerp(double a, double b, double t) { return a + (b - a) * t; }
inline double clamp(double x, double lo, double hi) { return std::min(hi, std::max(lo, x)); }

// piecewise-linear interpolation like numpy.interp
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
    fftN_ = nextPow2((int)std::lround(2048.0 * fs_ / 48000.0));
    fftN_ = std::max(fftN_, 1024);
    hop_ = fftN_ / 8;

    window_.resize(fftN_);
    winPow_ = 0.0;
    for (int i = 0; i < fftN_; ++i) {
        // periodic-symmetric Hann like numpy.hanning (symmetric)
        window_[i] = 0.5 - 0.5 * std::cos(2.0 * kPi * i / (fftN_ - 1));
        winPow_ += window_[i] * window_[i];
    }
    bitrev_.resize(fftN_);
    int bits = 0;
    while ((1 << bits) < fftN_) ++bits;
    for (int i = 0; i < fftN_; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b) r |= ((i >> b) & 1) << (bits - 1 - b);
        bitrev_[i] = r;
    }
    twiddle_.resize(fftN_ / 2);
    for (int i = 0; i < fftN_ / 2; ++i) twiddle_[i] = std::polar(1.0, -2.0 * kPi * i / fftN_);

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
        const double half = std::max(c * (std::pow(2.0, 0.5 / kFinePerOct) - 1.0), 2.5 * df);
        const int k0 = std::max(0, (int)std::ceil((c - half) / df));
        const int k1 = std::min(fftN_ / 2, (int)std::floor((c + half) / df));
        double sum = 0;
        wOffset_[i] = (int)wVal_.size();
        wStart_[i] = k0;
        for (int k = k0; k <= k1; ++k) {
            const double w = 1.0 - std::abs(k * df - c) / half;
            wVal_.push_back(std::max(0.0, w));
            sum += std::max(0.0, w);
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

    for (auto& c : ch_) {
        c.ic1.assign(nb, 0.0);
        c.ic2.assign(nb, 0.0);
        c.a0.assign(nb, 1.0);
        c.a1.assign(nb, 1.0);
        c.hist.assign(fftN_, 0.0f);
        c.keyHist.assign(fftN_, 0.0f);
        c.powState.assign(nf, -1.0);
        c.promState.assign(nf, 0.0);
        c.grState.assign(nf, 0.0);
    }
    fbuf_.assign(fftN_, {});
    for (int c = 0; c < kMaxChannels; ++c) {
        pf_[c].assign(nf, 0.0);
        L_[c].assign(nf, 0.0);
    }
    E_.assign(nf, 0.0);
    tmp_.assign(nf + 256, 0.0);
    D_.assign(nf, 0.0);
    r_.assign(nf, 0.0);
    sg_.assign(nf, 0.0);
    g_.assign(nb, 0.0);
    display_ = std::vector<std::atomic<float>>(nf);
    for (auto& d : display_) d.store(0.0f);

    // first fit synchronously, all three slots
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
    for (auto& c : ch_) {
        std::fill(c.ic1.begin(), c.ic1.end(), 0.0);
        std::fill(c.ic2.begin(), c.ic2.end(), 0.0);
        std::fill(c.a0.begin(), c.a0.end(), 1.0);
        std::fill(c.a1.begin(), c.a1.end(), 1.0);
        std::fill(c.hist.begin(), c.hist.end(), 0.0f);
        std::fill(c.keyHist.begin(), c.keyHist.end(), 0.0f);
        std::fill(c.powState.begin(), c.powState.end(), -1.0);
        std::fill(c.promState.begin(), c.promState.end(), 0.0);
        std::fill(c.grState.begin(), c.grState.end(), 0.0);
    }
    histPos_ = 0;
    hopPos_ = 0;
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
    fd.S.assign((size_t)nf * nb, 0.0);
    for (int f = 0; f < nf; ++f)
        for (int b = 0; b < nb; ++b) fd.S[(size_t)f * nb + b] = unitBellCut(fineFreq_[f], bandFc_[b], fd.q[b], fs_);

    // A = S^T S + lambda I  (nb x nb), Cholesky, then M = A^-1 S^T
    std::vector<double> A((size_t)nb * nb, 0.0);
    for (int i = 0; i < nb; ++i)
        for (int j = 0; j <= i; ++j) {
            double s = 0;
            for (int f = 0; f < nf; ++f) s += fd.S[(size_t)f * nb + i] * fd.S[(size_t)f * nb + j];
            A[(size_t)i * nb + j] = A[(size_t)j * nb + i] = s + (i == j ? kFitLambda : 0.0);
        }
    for (int j = 0; j < nb; ++j) {   // in-place lower Cholesky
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
    fd.M.assign((size_t)nb * nf, 0.0);
    std::vector<double> y(nb);
    for (int f = 0; f < nf; ++f) {
        for (int i = 0; i < nb; ++i) {   // forward: L y = s_f
            double t = fd.S[(size_t)f * nb + i];
            for (int k = 0; k < i; ++k) t -= A[(size_t)i * nb + k] * y[k];
            y[i] = t / A[(size_t)i * nb + i];
        }
        for (int i = nb - 1; i >= 0; --i) {   // backward: L^T x = y
            double t = y[i];
            for (int k = i + 1; k < nb; ++k) t -= A[(size_t)k * nb + i] * fd.M[(size_t)k * nf + f];
            fd.M[(size_t)i * nf + f] = t / A[(size_t)i * nb + i];
        }
    }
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
    if (fitChanged && nonRealtime_ && !fits_[front_].q.empty()) {
        acquireFit();   // refit immediately (offline only)
    } else if (fitChanged) {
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
        double wdb = 0;
        for (const auto& n : p.nodes) {
            if (!n.on) continue;
            const double z = std::log2(f / n.freq) / (std::max(0.05f, n.widthOct) / 2.355);
            wdb += n.gainDb * std::exp(-0.5 * z * z);
        }
        double w = std::pow(10.0, wdb / 20.0);
        w *= shelfWeight(f, p.lowCut, false, 0.3);
        w *= shelfWeight(f, p.highCut, true, 0.3);
        weight_[i] = w;
    }
    derivedFor_ = p;
    derivedValid_ = true;
}

// --------------------------------------------------------------------------
// FFT (radix-2, in place)
// --------------------------------------------------------------------------

void Engine::fft(std::vector<std::complex<double>>& a) const
{
    const int n = fftN_;
    for (int i = 0; i < n; ++i)
        if (i < bitrev_[i]) std::swap(a[i], a[bitrev_[i]]);
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1, step = n / len;
        for (int i = 0; i < n; i += len)
            for (int j = 0; j < half; ++j) {
                const auto t = a[i + j + half] * twiddle_[j * step];
                a[i + j + half] = a[i + j] - t;
                a[i + j] += t;
            }
    }
}

// --------------------------------------------------------------------------
// Analysis (audio thread, once per hop)
// --------------------------------------------------------------------------

void Engine::analyze()
{
    acquireFit();
    updateDerived();
    const FitData& fit = fits_[front_];
    const Params& p = p_;
    const int nf = (int)fineFreq_.size(), nb = (int)bandFc_.size();
    const int nAn = numCh_;

    // 1. spectrum -> power on fine grid (with short averaging)
    for (int c = 0; c < nAn; ++c) {
        const auto& h = useKey_ ? ch_[c].keyHist : ch_[c].hist;
        for (int i = 0; i < fftN_; ++i) fbuf_[i] = {h[(histPos_ + i) % fftN_] * window_[i], 0.0};
        fft(fbuf_);
        auto& ps = ch_[c].powState;
        for (int i = 0; i < nf; ++i) {
            double s = 0;
            const double* w = &wVal_[wOffset_[i]];
            for (int k = 0; k < wCount_[i]; ++k) s += std::norm(fbuf_[wStart_[i] + k]) * w[k];
            s *= 2.0 / winPow_;
            ps[i] = ps[i] < 0 ? s : 0.7 * ps[i] + 0.3 * s;
        }
    }
    // stereo link on power
    for (int c = 0; c < nAn; ++c)
        for (int i = 0; i < nf; ++i) {
            double v = ch_[c].powState[i];
            if (nAn > 1) {
                const double mean = 0.5 * (ch_[0].powState[i] + ch_[1].powState[i]);
                v = p.link * mean + (1.0 - p.link) * v;
            }
            L_[c][i] = 10.0 * std::log10(v + 1e-20);
        }

    // envelope parameters
    const int wPts = std::max(3, (int)std::lround(envWidthOct(p.detail) * kFinePerOct) | 1);
    const int halfW = wPts / 2;
    const int rank = (int)(wPts * 0.35);
    const int uSize = std::max(3, (wPts / 2) | 1), uHalf = uSize / 2;
    const bool soft = p.mode == Params::Mode::Soft;
    const double al = soft ? detectAlpha(p.detail) : 0.4;
    const double thr = interp(p.depth, {0, 10}, {10.0, 1.0});
    const double strength = interp(p.depth, {0, 5, 10}, {0.2, 0.75, 1.0});
    const double T = interp(p.depth, {0, 10}, {-10.0, -70.0});
    const double spThr = softplus(-thr), sp20 = softplus(-20.0);

    for (int c = 0; c < nAn; ++c) {
        const auto& L = L_[c];
        // 2. adaptive reference: low percentile + box smoothing
        for (int i = 0; i < nf; ++i) {
            for (int k = -halfW; k <= halfW; ++k) tmp_[k + halfW] = L[std::clamp(i + k, 0, nf - 1)];
            std::nth_element(tmp_.begin(), tmp_.begin() + rank, tmp_.begin() + wPts);
            r_[i] = tmp_[rank];
        }
        for (int i = 0; i < nf; ++i) {
            double s = 0;
            for (int k = -uHalf; k <= uHalf; ++k) s += r_[std::clamp(i + k, 0, nf - 1)];
            E_[i] = s / uSize;
        }
        auto& ch = ch_[c];
        for (int i = 0; i < nf; ++i) {
            // 3a. smoothed prominence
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
            // 3b. noise gate, depth curve, max cut
            d *= clamp((L[i] - p.noiseFloorDb) / 10.0, 0.0, 1.0);
            d = std::min(d * weight_[i], (double)p.maxCutDb);
            // 3c. attack / release
            const double ar = d > ch.grState[i] ? aAtk_[i] : aRel_[i];
            ch.grState[i] = ar * ch.grState[i] + (1.0 - ar) * d;
        }
    }
    // channels not analysed separately (mono) share nothing; nothing to copy.

    // 4. fit band cuts so the cascade reproduces the curve
    for (int c = 0; c < nAn; ++c) {
        const auto& Dt = ch_[c].grState;
        for (int b = 0; b < nb; ++b) {
            double s = 0;
            const double* m = &fit.M[(size_t)b * nf];
            for (int f = 0; f < nf; ++f) s += m[f] * Dt[f];
            g_[b] = clamp(s, 0.0, p.maxCutDb);
        }
        for (int it = 0; it < kFitIterations; ++it) {
            for (int f = 0; f < nf; ++f) {
                double s = 0;
                const double* srow = &fit.S[(size_t)f * nb];
                for (int b = 0; b < nb; ++b) s += srow[b] * g_[b];
                sg_[f] = Dt[f] - s;
            }
            for (int b = 0; b < nb; ++b) {
                double s = 0;
                const double* m = &fit.M[(size_t)b * nf];
                for (int f = 0; f < nf; ++f) s += m[f] * sg_[f];
                g_[b] = clamp(g_[b] + s, 0.0, p.maxCutDb);
            }
        }
        auto& ch = ch_[c];
        for (int b = 0; b < nb; ++b) {
            ch.a0[b] = ch.a1[b];
            ch.a1[b] = std::pow(10.0, -g_[b] / 40.0);
        }
    }
    for (int i = 0; i < nf; ++i) display_[i].store((float)ch_[0].grState[i], std::memory_order_relaxed);
}

void Engine::copyDisplayCurve(float* dst, int n) const
{
    const int m = std::min(n, (int)display_.size());
    for (int i = 0; i < m; ++i) dst[i] = display_[i].load(std::memory_order_relaxed);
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
    const FitData* fit = &fits_[front_];
    const int nb = (int)bandFc_.size();

    int i = 0;
    while (i < numSamples) {
        const int take = std::min(hop_ - hopPos_, numSamples - i);

        // M/S encode (in place on the io buffers)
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
            // history for analysis (input before processing)
            for (int s = 0; s < take; ++s) ch.hist[(histPos_ + s) % fftN_] = x[s];
            if (useKey_) {
                const float* k = key[std::min(c, keyChannels - 1)] + i;
                if (ms && keyChannels >= 2) {
                    const float* k0 = key[0] + i;
                    const float* k1 = key[1] + i;
                    for (int s = 0; s < take; ++s)
                        ch.keyHist[(histPos_ + s) % fftN_] = c == 0 ? 0.5f * (k0[s] + k1[s]) : 0.5f * (k0[s] - k1[s]);
                } else {
                    for (int s = 0; s < take; ++s) ch.keyHist[(histPos_ + s) % fftN_] = k[s];
                }
            }
            // filter cascade with per-sample linear gain ramps
            const double* q = fit->q.data();
            for (int s = 0; s < take; ++s) {
                const double t = (double)(hopPos_ + s + 1) / hop_;
                double v = x[s];
                for (int b = 0; b < nb; ++b) {
                    const double A = ch.a0[b] + (ch.a1[b] - ch.a0[b]) * t;
                    const double k = 1.0 / (q[b] * A);
                    const double g = bandG_[b];
                    const double a1 = 1.0 / (1.0 + g * (g + k));
                    const double a2 = g * a1, a3 = g * a2;
                    const double v3 = v - ch.ic2[b];
                    const double v1 = a1 * ch.ic1[b] + a2 * v3;
                    const double v2 = ch.ic2[b] + a2 * ch.ic1[b] + a3 * v3;
                    ch.ic1[b] = 2.0 * v1 - ch.ic1[b];
                    ch.ic2[b] = 2.0 * v2 - ch.ic2[b];
                    v += k * (A * A - 1.0) * v1;
                }
                x[s] = (float)v;
            }
        }
        // M/S decode
        if (ms) {
            for (int s = i; s < i + take; ++s) {
                const float m = io[0][s], sd = io[1][s];
                io[0][s] = m + sd;
                io[1][s] = m - sd;
            }
        }
        histPos_ = (histPos_ + take) % fftN_;
        hopPos_ += take;
        i += take;
        if (hopPos_ >= hop_) {
            hopPos_ = 0;
            analyze();                 // may swap in a new fit (Q + matrices)
            fit = &fits_[front_];
        }
    }
}

}  // namespace zerores
