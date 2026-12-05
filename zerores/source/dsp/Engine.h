// ZeroRes - zero-latency dynamic resonance suppressor
// Real-time DSP engine. Plain C++20, no framework dependency.
//
// Audio path : cascade of TPT state-variable bell filters (fixed frequency,
//              only gain/Q coefficients move) -> zero added latency.
//              Bands with no reduction are skipped entirely; coefficients are
//              computed every 16 samples and linearly interpolated.
// Side path  : causal STFT analysis. The work for one analysis frame is split
//              into small stages executed every 16 samples during the next hop,
//              so the CPU cost per audio callback stays flat (no spikes at
//              small buffer sizes). Result is a desired cut curve on a fine
//              log-frequency grid, fitted to the band gains (least squares).
//
// Threading  : process() / setParams() are real-time safe (no locks, no
//              allocation). The fit matrix depends on Q (detail knob) and is
//              rebuilt on a background worker, published through a lock-free
//              triple buffer together with the matching Q values. In
//              non-realtime mode (offline bounce) it is rebuilt synchronously,
//              which makes renders deterministic.
#pragma once

#include <array>
#include <atomic>
#include <complex>
#include <cstdint>
#include <thread>
#include <vector>

namespace zerores {

struct Params {
    enum class Mode { Soft = 0, Hard = 1 };
    Mode mode = Mode::Soft;
    float depth = 5.0f;    // 0..10
    float detail = 5.0f;   // 0..10
    float attack = 4.0f;   // 0..10
    float release = 4.0f;  // 0..10
    float tiltDetailLo = 0, tiltDetailHi = 0;   // -1..1 (below ~500 Hz / above ~2 kHz)
    float tiltAttackLo = 0, tiltAttackHi = 0;
    float tiltReleaseLo = 0, tiltReleaseHi = 0;
    float maxCutDb = 40.0f;
    float link = 1.0f;       // 0..1
    bool midSide = false;
    float lowCut = 150.0f;   // processing range
    float highCut = 16000.0f;
    float noiseFloorDb = -70.0f;

    static constexpr int kNodes = 4;
    struct Node {
        bool on = false;
        float freq = 1000.0f;
        float gainDb = 0.0f;   // + = more processing here ("inverse EQ")
        float widthOct = 1.0f;
        bool operator==(const Node&) const = default;
    };
    std::array<Node, kNodes> nodes{};
};

class Engine {
public:
    static constexpr int kMaxChannels = 2;
    static constexpr int kSubBlock = 16;   // coefficient / analysis-stage granularity

    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Non real-time. Allocates, computes the first fit, starts the worker.
    void prepare(double sampleRate, int numChannels);
    void reset();

    // Offline rendering (DAW bounce): refit synchronously so the result is
    // deterministic and identical between renders. Not real-time safe.
    void setNonRealtime(bool nonRealtime) { nonRealtime_ = nonRealtime; }

    // Real-time safe (when not in non-realtime mode).
    void setParams(const Params& p);

    // In-place processing of numChannels (1 or 2) channels.
    // key/keyChannels: optional sidechain (nullptr = use the input).
    void process(float* const* io, int numChannels, int numSamples,
                 const float* const* key = nullptr, int keyChannels = 0);

    // Always 0: the audio path has no lookahead or block delay.
    static constexpr int latencySamples() { return 0; }

    // ---- display / test access (lock-free, approximate) ----
    int numFine() const { return (int)fineFreq_.size(); }
    const std::vector<double>& fineFreqs() const { return fineFreq_; }
    // desired cut (dB, >= 0) on the fine grid, channel 0
    void copyDisplayCurve(float* dst, int n) const;
    // analysed input level (dB) on the fine grid, channel 0
    void copyDisplaySpectrum(float* dst, int n) const;
    int numBands() const { return (int)bandFc_.size(); }
    const std::vector<double>& bandFreqs() const { return bandFc_; }
    double fftSize() const { return fftN_; }
    int hopSize() const { return hop_; }
    bool fitPending() const;
    int activeBands() const { return activeDisplay_.load(std::memory_order_relaxed); }

    // Depth curve ("inverse EQ" + processing range) in dB at frequency f.
    // Shared by the engine and the editor so the drawn curve is exact.
    static double depthCurveDb(const Params& p, double f);

private:
    struct FitData {
        std::vector<double> q;                 // nb
        // sparse S (nf rows over bands) and M (nb rows over fine points)
        std::vector<double> S, M;              // packed row data
        std::vector<int> sStart, sLen, sOff;   // per fine row
        std::vector<int> mStart, mLen, mOff;   // per band row
        float detail = -1, tLo = 0, tHi = 0;
    };

    void computeFit(FitData& fd, float detail, float tLo, float tHi) const;
    void updateDerived();
    void beginAnalysis();          // at hop boundary: snapshot frames, stage = 0
    void runStage(int stage);      // one slice of analysis work
    void finishAnalysis();         // run any remaining stages
    void applyTargets();           // at hop boundary: new gain ramps + active lists
    void computeCoeffs(int c, int hopPos);
    void realFft(const std::vector<double>& in, std::vector<std::complex<double>>& out);
    void workerLoop();
    void acquireFit();

    // configuration
    double fs_ = 48000.0;
    int numCh_ = 2;
    int fftN_ = 2048, hop_ = 256;
    std::vector<double> window_;
    double winPow_ = 1.0;
    std::vector<int> bitrev_;                   // for N/2 complex FFT
    std::vector<std::complex<double>> twiddle_; // N/2 FFT twiddles
    std::vector<std::complex<double>> rtw_;     // real-FFT post-processing

    std::vector<double> bandFc_, bandG_;        // nb
    std::vector<double> fineFreq_;              // nf
    std::vector<int> wStart_, wCount_, wOffset_;
    std::vector<double> wVal_;

    // parameters
    Params p_{};
    Params derivedFor_{};
    bool derivedValid_ = false;
    std::vector<double> aAtk_, aRel_, weight_;  // nf

    // fit triple buffer
    std::array<FitData, 3> fits_;
    int front_ = 0;
    std::atomic<int> middle_{1};                // index | kNewBit
    int back_ = 2;                              // worker-owned
    static constexpr int kNewBit = 4;
    std::atomic<uint32_t> reqSeq_{0};
    std::atomic<float> reqDetail_{5}, reqTLo_{0}, reqTHi_{0};
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> doneSeq_{0};
    std::thread worker_;
    bool nonRealtime_ = false;

    // per-channel state
    struct Chan {
        std::vector<double> a0, a1, next;       // nb linear gain (A = 10^(dB/40)): ramp start/end, next target
        std::vector<int> active;                // indices of bands with reduction
        int numActive = 0;
        std::vector<float> hist, keyHist;       // N analysis history (circular)
        std::vector<double> frame;              // N windowed snapshot
        std::vector<std::complex<double>> spec; // N/2+1
        std::vector<double> powState, promState, grState, L;   // nf
        std::vector<double> g, sg;              // fit scratch (nb / nf)
    };
    std::array<Chan, kMaxChannels> ch_;
    int histPos_ = 0;
    int hopPos_ = 0;
    int stage_ = 0, numStages_ = 0;
    bool analysisPending_ = false;
    bool useKey_ = false, useKeyFrame_ = false;

    // filter state and coefficients, band-interleaved: index 2*b + channel,
    // so one 16-byte load holds both channels of a band (stereo SIMD)
    std::vector<double> ic1_, ic2_, c1_, c2_, c3_, cm_, d1_, d2_, d3_, dm_;
    std::vector<int> uActive_;                  // union of active bands over channels
    int uNum_ = 0;

    void cascadeMono(float* x, int n);
    void cascadeStereo(float* xl, float* xr, int n);

    // scratch (preallocated)
    std::vector<std::complex<double>> fbuf_;
    std::vector<double> E_, tmp_, r_;

    // display
    std::vector<std::atomic<float>> display_, displaySpec_;
    std::atomic<int> activeDisplay_{0};
};

}  // namespace zerores
