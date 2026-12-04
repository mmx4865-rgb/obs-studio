/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * DSP engine (no VST / OS dependencies, header only). ZERO LATENCY.
 *
 * Signal flow per sample (all channels linked):
 *
 *   input * makeup(-threshold)
 *     -> linked peak detection
 *     -> required gain = ceiling / peak
 *     -> gain computer:
 *          attack : instant (the gain drops to what this very sample needs)
 *          hold   : the reduced gain is held (20 ms, or the release time
 *                   if shorter) so it does not ripple between the peaks
 *                   of low frequency waves (ripple = distortion). 20 ms
 *                   keeps a steady 25 Hz sine distortion free.
 *          release: fixed or program dependent, never above what the
 *                   current sample needs
 *     -> applied to the SAME sample (no delay line)
 *     -> final safety clip at the ceiling
 *
 * Brickwall guarantee: after every step the gain is <= the gain the
 * current sample requires, so |output| <= ceiling without any lookahead.
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace clearmax {

/* ---- parameter ranges ------------------------------------------------ */

constexpr double kThresholdMinDb = -30.0;
constexpr double kThresholdMaxDb = 0.0;
constexpr double kCeilingMinDb = -30.0;
constexpr double kCeilingMaxDb = 0.0;
constexpr double kReleaseMinMs = 1.0;
constexpr double kReleaseMaxMs = 1000.0;
constexpr double kHoldMaxMs = 50.0;
constexpr double kDefaultHoldMs = 20.0; /* clean down to 25 Hz */
constexpr double kMinSampleRate = 8000.0;
constexpr double kMaxSampleRate = 384000.0;

constexpr int kMaxChannels = 2;

/* auto release */
constexpr double kAutoFastScale = 0.3;
constexpr double kAutoSlowScale = 3.0;
constexpr double kAutoAvgMs = 400.0;
constexpr float kAutoTransientRatio = 0.70794578f; /* -3 dB */

inline float db_to_lin(double db)
{
	return (float)std::pow(10.0, db / 20.0);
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
	double hold_ms = kDefaultHoldMs; /* internal, not exposed to the user */
};

class Limiter {
public:
	Limiter() { set_sample_rate(48000.0); }

	void set_sample_rate(double sr)
	{
		if (!(sr >= kMinSampleRate))
			sr = kMinSampleRate;
		if (sr > kMaxSampleRate)
			sr = kMaxSampleRate;
		sample_rate_ = sr;
		set_params(params_);
	}

	double sample_rate() const { return sample_rate_; }

	/* Real-time safe (no allocation, no state reset). */
	void set_params(const Params &in)
	{
		Params p = in;
		p.threshold_db = clamp(p.threshold_db, kThresholdMinDb, kThresholdMaxDb);
		p.ceiling_db = clamp(p.ceiling_db, kCeilingMinDb, kCeilingMaxDb);
		p.release_ms = clamp(p.release_ms, kReleaseMinMs, kReleaseMaxMs);
		p.hold_ms = clamp(p.hold_ms, 0.0, kHoldMaxMs);
		params_ = p;

		input_gain_ = db_to_lin(-p.threshold_db);
		ceiling_ = db_to_lin(p.ceiling_db);
		release_coef_ = time_coef(p.release_ms);
		release_fast_coef_ = time_coef(p.release_ms * kAutoFastScale);
		release_slow_coef_ = time_coef(p.release_ms * kAutoSlowScale);
		avg_coef_ = time_coef(kAutoAvgMs);
		/* never hold longer than the release the user asked for */
		const double hold_ms = p.hold_ms < p.release_ms ? p.hold_ms : p.release_ms;
		hold_samples_ = (uint32_t)(sample_rate_ * hold_ms / 1000.0 + 0.5);
		if (hold_left_ > hold_samples_)
			hold_left_ = hold_samples_;
	}

	const Params &params() const { return params_; }

	/* always zero: no lookahead, no delay line */
	static constexpr int latency() { return 0; }

	void reset()
	{
		gain_ = 1.0f;
		avg_gain_ = 1.0f;
		hold_left_ = 0;
	}

	/*
	 * Process `frames` samples. `in` and `out` may point to the same
	 * buffers (in-place). Channels beyond kMaxChannels are ignored;
	 * a null channel pointer is treated as silence / not written.
	 */
	void process(const float *const *in, float *const *out, int channels, int frames)
	{
		if (frames <= 0 || channels <= 0 || !in || !out)
			return;
		if (channels > kMaxChannels)
			channels = kMaxChannels;

		float block_in = 0.0f, block_out = 0.0f, block_gain = 1.0f;

		for (int i = 0; i < frames; i++) {
			float x[kMaxChannels] = {0.0f, 0.0f};
			float peak = 0.0f;

			for (int c = 0; c < channels; c++) {
				float v = in[c] ? in[c][i] : 0.0f;
				if (!std::isfinite(v))
					v = 0.0f; /* never let NaN/Inf poison the state */
				x[c] = v;
				float a = std::fabs(v);
				if (a > block_in)
					block_in = a;
				a *= input_gain_;
				if (a > peak)
					peak = a;
			}

			const float required = peak > ceiling_ ? ceiling_ / peak : 1.0f;

			if (required <= gain_) {
				/* attack: instant, then hold */
				gain_ = required;
				hold_left_ = hold_samples_;
			} else if (hold_left_ > 0) {
				hold_left_--;
			} else {
				/* release towards what this sample allows (<= 1) */
				float coef = release_coefficient();
				gain_ = required + coef * (gain_ - required);
			}
			avg_gain_ = gain_ + avg_coef_ * (avg_gain_ - gain_);
			if (gain_ < block_gain)
				block_gain = gain_;

			const float g = gain_ * input_gain_;

			for (int c = 0; c < channels; c++) {
				float y = x[c] * g;
				if (y > ceiling_)
					y = ceiling_;
				else if (y < -ceiling_)
					y = -ceiling_;

				float a = std::fabs(y);
				if (a > block_out)
					block_out = a;
				if (out[c])
					out[c][i] = y;
			}
		}

		/* meters: peak-hold until the GUI reads them */
		if (block_in > meter_in_)
			meter_in_ = block_in;
		if (block_out > meter_out_)
			meter_out_ = block_out;
		if (block_gain < meter_gain_)
			meter_gain_ = block_gain;
	}

	/* Read and clear the meters (called by the GUI thread). Races are
	 * harmless: at worst one block of metering is lost. */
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
		if (!(v >= lo)) /* also catches NaN */
			return lo;
		return v > hi ? hi : v;
	}

	float time_coef(double ms) const
	{
		if (ms <= 0.0)
			return 0.0f;
		return (float)std::exp(-1.0 / (sample_rate_ * ms / 1000.0));
	}

	float release_coefficient() const
	{
		if (!params_.auto_release)
			return release_coef_;

		float ratio = avg_gain_ > 0.0f ? gain_ / avg_gain_ : 1.0f;
		float t = (1.0f - ratio) / (1.0f - kAutoTransientRatio);
		if (t < 0.0f)
			t = 0.0f;
		else if (t > 1.0f)
			t = 1.0f;
		return release_slow_coef_ + t * (release_fast_coef_ - release_slow_coef_);
	}

	Params params_;
	double sample_rate_ = 48000.0;

	float input_gain_ = 1.0f;
	float ceiling_ = 1.0f;
	float release_coef_ = 0.0f;
	float release_fast_coef_ = 0.0f;
	float release_slow_coef_ = 0.0f;
	float avg_coef_ = 0.0f;
	uint32_t hold_samples_ = 0;
	uint32_t hold_left_ = 0;

	float gain_ = 1.0f;
	float avg_gain_ = 1.0f;

	volatile float meter_in_ = 0.0f;
	volatile float meter_out_ = 0.0f;
	volatile float meter_gain_ = 1.0f;
};

} // namespace clearmax
