/*
 * P1 LIMITER - zero latency brickwall limiter / maximizer
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * DSP engine (header only, no VST / OS dependencies). ZERO LATENCY.
 *
 * Per sample, all channels linked:
 *
 *   x * makeup                      makeup = -THRESHOLD dB (W1 style: lower
 *                                   threshold = louder, peaks that reached
 *                                   the threshold now reach the ceiling)
 *   -> peak level L (dBFS)
 *   -> static curve                 soft knee W dB either side of CEILING:
 *                                     L <= D-W : out = L
 *                                     |L-D| < W: out = L - (L-D+W)^2 / 4W
 *                                     L >= D+W : out = D
 *                                   monotonic, never above D, slope 1 -> 0
 *   -> required gain = out - L
 *   -> gain computer                attack instant (same sample)
 *                                   hold   min(20 ms, release): keeps the
 *                                          gain from rippling between the
 *                                          peaks of bass notes (distortion)
 *                                   release one-pole in the dB domain,
 *                                          time constant = RELEASE ms;
 *                                          AUTO RELEASE stretches it up to
 *                                          3.5x the deeper the reduction
 *   -> applied to the SAME sample, then hard clip at +/- ceiling
 *
 * THRESHOLD, CEILING and the makeup gain are smoothed over 20 ms so moving
 * a knob never zippers. The brickwall holds on every sample regardless:
 * the gain is never above what the current sample needs for the current
 * (smoothed) ceiling.
 *
 * Fixes over the original P1 LimiterDSP:
 *   - knee curve: reduction used to fall back to 0 dB right below the
 *     ceiling (-1.1 dBFS got 0.17 dB while -4 dBFS got 1.2 dB)
 *   - release ran ~1.7x slower than set (envelope and gain both smoothed)
 *   - low frequency distortion (-47 dB THD+N at 30-50 Hz): hold stage
 *   - auto release was updated once per block from the last sample only
 */

#pragma once

#include <cmath>
#include <cstdint>

namespace p1 {

constexpr double kThresholdMinDb = -24.0;
constexpr double kThresholdMaxDb = 0.0;
constexpr double kCeilingMinDb = -12.0;
constexpr double kCeilingMaxDb = 0.0;
constexpr double kReleaseMinMs = 10.0;
constexpr double kReleaseMaxMs = 1000.0;

constexpr double kKneeDb = 1.0;           /* W: knee half width */
constexpr double kHoldMs = 20.0;          /* clean down to 25 Hz */
constexpr double kSmoothMs = 20.0;        /* parameter smoothing */
constexpr double kAutoReleaseMax = 3.5;   /* release stretch at depth */
constexpr double kAutoReleaseDepthDb = 12.0;

constexpr double kMinSampleRate = 8000.0;
constexpr double kMaxSampleRate = 384000.0;
constexpr int kMaxChannels = 2;

inline double db_to_lin(double db)
{
	return std::pow(10.0, db / 20.0);
}

inline double lin_to_db(double lin)
{
	return lin > 1e-9 ? 20.0 * std::log10(lin) : -180.0;
}

struct Params {
	double threshold_db = -6.0;
	double ceiling_db = -1.0;
	double release_ms = 50.0;
	bool auto_release = true;
};

/* Static curve: output level (dB) for an input peak level (dB). */
inline double static_curve(double level_db, double ceiling_db)
{
	const double lo = ceiling_db - kKneeDb, hi = ceiling_db + kKneeDb;
	if (level_db <= lo)
		return level_db;
	if (level_db >= hi)
		return ceiling_db;
	const double d = level_db - lo;
	return level_db - d * d / (4.0 * kKneeDb);
}

class Limiter {
public:
	Limiter() { set_sample_rate(48000.0); }

	/* call while not processing */
	void set_sample_rate(double sr)
	{
		if (!(sr >= kMinSampleRate))
			sr = kMinSampleRate;
		if (sr > kMaxSampleRate)
			sr = kMaxSampleRate;
		sample_rate_ = sr;
		smooth_coef_ = (float)time_coef(kSmoothMs);
		set_params(params_);
		snap_smoothing();
	}

	double sample_rate() const { return sample_rate_; }

	/* real-time safe: no allocation, no state reset */
	void set_params(const Params &in)
	{
		Params p = in;
		p.threshold_db = clamp(p.threshold_db, kThresholdMinDb, kThresholdMaxDb);
		p.ceiling_db = clamp(p.ceiling_db, kCeilingMinDb, kCeilingMaxDb);
		p.release_ms = clamp(p.release_ms, kReleaseMinMs, kReleaseMaxMs);
		params_ = p;

		makeup_target_ = (float)db_to_lin(-p.threshold_db);
		ceiling_target_ = (float)db_to_lin(p.ceiling_db);
		release_coef_ = (float)time_coef(p.release_ms);
		release_slow_coef_ = (float)time_coef(p.release_ms * kAutoReleaseMax);
		const double hold = p.release_ms < kHoldMs ? p.release_ms : kHoldMs;
		hold_samples_ = (uint32_t)(sample_rate_ * hold / 1000.0 + 0.5);
		if (hold_left_ > hold_samples_)
			hold_left_ = hold_samples_;
	}

	const Params &params() const { return params_; }

	static constexpr int latency() { return 0; }

	/* jump the smoothed parameters to their targets (e.g. on resume) */
	void snap_smoothing()
	{
		makeup_ = makeup_target_;
		ceiling_ = ceiling_target_;
	}

	void reset()
	{
		gain_ln_ = 0.0f;
		hold_left_ = 0;
		snap_smoothing();
	}

	/* `in` and `out` may alias; null channels are silence / not written */
	void process(const float *const *in, float *const *out, int channels, int frames)
	{
		if (frames <= 0 || channels <= 0 || !in || !out)
			return;
		if (channels > kMaxChannels)
			channels = kMaxChannels;

		/* natural-log gain units: ln(10)/20 per dB */
		static const float kDepthLn = (float)(-kAutoReleaseDepthDb * 0.11512925464970228);
		float block_in = 0.0f, block_out = 0.0f, block_gain = 1.0f;

		for (int i = 0; i < frames; i++) {
			makeup_ = makeup_target_ + smooth_coef_ * (makeup_ - makeup_target_);
			ceiling_ = ceiling_target_ + smooth_coef_ * (ceiling_ - ceiling_target_);

			float x[kMaxChannels] = {0.0f, 0.0f};
			float peak = 0.0f;
			for (int c = 0; c < channels; c++) {
				float v = in[c] ? in[c][i] : 0.0f;
				if (!std::isfinite(v))
					v = 0.0f; /* NaN / Inf never reach the state */
				x[c] = v;
				const float a = std::fabs(v);
				if (a > block_in)
					block_in = a;
				if (a > peak)
					peak = a;
			}
			peak *= makeup_;

			/* gain the static curve asks for, as ln(gain) (0 below the knee) */
			float required_ln = 0.0f;
			if (peak > ceiling_ * knee_lo_ratio_) {
				const double l = lin_to_db(peak), d = lin_to_db(ceiling_);
				double req = (static_curve(l, d) - l) * 0.11512925464970228;
				const double hard = std::log((double)ceiling_ / (double)peak); /* exact brickwall */
				if (req > hard)
					req = hard;
				required_ln = (float)req;
			}

			if (required_ln <= gain_ln_) {
				gain_ln_ = required_ln; /* instant attack */
				hold_left_ = hold_samples_;
			} else if (hold_left_ > 0) {
				hold_left_--;
			} else {
				float coef = release_coef_;
				if (params_.auto_release) {
					/* 0 at no reduction .. 1 at >= 12 dB */
					float depth = gain_ln_ / kDepthLn;
					if (depth > 1.0f)
						depth = 1.0f;
					coef += depth * (release_slow_coef_ - release_coef_);
				}
				gain_ln_ = required_ln + coef * (gain_ln_ - required_ln);
				if (gain_ln_ > -1e-7f)
					gain_ln_ = 0.0f; /* settled: exactly unity */
			}

			const float gain = gain_ln_ < 0.0f ? std::exp(gain_ln_) : 1.0f;
			if (gain < block_gain)
				block_gain = gain;

			const float g = gain * makeup_;
			for (int c = 0; c < channels; c++) {
				float y = x[c] * g;
				if (y > ceiling_)
					y = ceiling_;
				else if (y < -ceiling_)
					y = -ceiling_;
				const float a = std::fabs(y);
				if (a > block_out)
					block_out = a;
				if (out[c])
					out[c][i] = y;
			}
		}

		if (block_in > meter_in_)
			meter_in_ = block_in;
		if (block_out > meter_out_)
			meter_out_ = block_out;
		if (block_gain < meter_gain_)
			meter_gain_ = block_gain;
	}

	/* GUI thread: read and clear the peak-hold meters (benign race) */
	void take_meters(float &in_peak, float &out_peak, float &min_gain)
	{
		in_peak = meter_in_;
		out_peak = meter_out_;
		min_gain = meter_gain_;
		meter_in_ = 0.0f;
		meter_out_ = 0.0f;
		meter_gain_ = 1.0f;
	}

private:
	template<typename T> static T clamp(T v, T lo, T hi)
	{
		if (!(v >= lo)) /* catches NaN too */
			return lo;
		return v > hi ? hi : v;
	}

	double time_coef(double ms) const { return ms > 0.0 ? std::exp(-1.0 / (sample_rate_ * ms / 1000.0)) : 0.0; }

	Params params_;
	double sample_rate_ = 48000.0;

	float makeup_target_ = 1.0f, makeup_ = 1.0f;
	float ceiling_target_ = 1.0f, ceiling_ = 1.0f;
	float smooth_coef_ = 0.0f;
	const float knee_lo_ratio_ = (float)db_to_lin(-kKneeDb);

	float release_coef_ = 0.0f, release_slow_coef_ = 0.0f;
	uint32_t hold_samples_ = 0, hold_left_ = 0;
	float gain_ln_ = 0.0f; /* ln(gain) <= 0 */

	volatile float meter_in_ = 0.0f;
	volatile float meter_out_ = 0.0f;
	volatile float meter_gain_ = 1.0f;
};

} // namespace p1
