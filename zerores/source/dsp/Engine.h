// ZeroRes - zero-latency dynamic resonance suppressor
// Real-time DSP engine. Plain C++17, no framework dependency.
//
// Audio path : cascade of TPT state-variable bell filters (fixed frequency
//              and Q per band, only the gain moves) -> zero added latency.
// Side path  : causal STFT analysis every `hop` samples; computes a desired
//              cut curve on a fine log-frequency grid and fits the band gains
//              so the filter cascade reproduces it (least squares).
//
// Threading  : process() / setParams() are real-time safe (no locks, no
//              allocation). The fit matrix depends on Q (detail knob) and is
//              rebuilt on a background worker, published through a lock-free
//              triple buffer together with the matching Q values.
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
    // desired cut (dB, >= 0) on the fine grid for channel 0
    void copyDisplayCurve(float* dst, int n) const;
    int numBands() const { return (int)bandFc_.size(); }
    const std::vector<double>& bandFreqs() const { return bandFc_; }
    double fftSize() const { return fftN_; }
    int hopSize() const { return hop_; }
    bool fitPending() const;

private:
    struct FitData {
        std::vector<double> q;   // nb
        std::vector<double> S;   // nf x nb  (row major): cut dB at fine f for 1 dB on band b
        std::vector<double> M;   // nb x nf  regularised pseudo-inverse
        float detail = -1, tLo = 0, tHi = 0;
    };

    void computeFit(FitData& fd, float detail, float tLo, float tHi) const;
    void updateDerived();
    void analyze();
    void fft(std::vector<std::complex<double>>& a) const;
    void workerLoop();
    void acquireFit();

    // configuration
    double fs_ = 48000.0;
    int numCh_ = 2;
    int fftN_ = 2048, hop_ = 256;
    std::vector<double> window_;
    double winPow_ = 1.0;
    std::vector<int> bitrev_;
    std::vector<std::complex<double>> twiddle_;

    std::vector<double> bandFc_, bandG_;          // nb
    std::vector<double> fineFreq_;                // nf
    std::vector<int> wStart_, wCount_;            // fine-point bin weights (sparse)
    std::vector<double> wVal_;
    std::vector<int> wOffset_;

    // parameters
    Params p_{};
    Params derivedFor_{};
    bool derivedValid_ = false;
    std::vector<double> aAtk_, aRel_, weight_;    // nf

    // fit triple buffer
    std::array<FitData, 3> fits_;
    int front_ = 0;
    std::atomic<int> middle_{1};                  // index | kNewBit
    int back_ = 2;                                // worker-owned
    static constexpr int kNewBit = 4;
    std::atomic<uint32_t> reqSeq_{0};
    std::atomic<float> reqDetail_{5}, reqTLo_{0}, reqTHi_{0};
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> doneSeq_{0};
    std::thread worker_;
    bool nonRealtime_ = false;

    // per-channel state
    struct Chan {
        std::vector<double> ic1, ic2;             // nb filter states
        std::vector<double> a0, a1;               // nb linear gain ramp (A = 10^(dB/40))
        std::vector<float> hist;                  // N analysis history (circular)
        std::vector<float> keyHist;
        std::vector<double> powState, promState, grState;   // nf
    };
    std::array<Chan, kMaxChannels> ch_;
    int histPos_ = 0;
    int hopPos_ = 0;
    bool useKey_ = false;

    // scratch (preallocated)
    std::vector<std::complex<double>> fbuf_;
    std::vector<double> pf_[kMaxChannels], L_[kMaxChannels];
    std::vector<double> E_, tmp_, D_, r_, g_, sg_;
    std::vector<float> ms_[2];

    // display
    std::vector<std::atomic<float>> display_;
};

}  // namespace zerores
