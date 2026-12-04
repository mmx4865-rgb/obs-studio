/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * DSP engine (no VST / OS dependencies, header only).
 *
 * Signal flow per sample (all channels linked):
 *
 *   input * makeup(-threshold)
 *     -> linked peak detection
 *     -> required gain = ceiling / peak
 *     -> sliding window minimum over the lookahead window
 *     -> moving average of the same length (smooth attack ramp)
 *     -> release smoothing (fixed or program dependent)
 *     -> applied to the lookahead-delayed audio
 *     -> final safety clip at the ceiling
 *
 * With window W the audio is delayed by W-1 samples. Because the minimum
 * hold and the average both span W samples, the averaged gain is already
 * at (or below) the gain a peak needs when that peak leaves the delay
 * line, so the limiter never overshoots the ceiling.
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
constexpr double kLookaheadMaxMs = 10.0;
constexpr double kMaxSampleRate = 384000.0;

constexpr int kMaxChannels = 2;

/* maximum lookahead window in samples (delay + 1) */
constexpr size_t kMaxWindow = (size_t)(kMaxSampleRate * kLookaheadMaxMs / 1000.0) + 2;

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
	double lookahead_ms = 2.0;
};

class Limiter {
public:
	Limiter() { set_sample_rate(48000.0); }

	/* Not real-time safe with respect to process(): call while not
	 * processing (VST hosts only change the rate while suspended). */
	void set_sample_rate(double sr)
	{
		if (!(sr >= 8000.0))
			sr = 8000.0;
		if (sr > kMaxSampleRate)
			sr = kMaxSampleRate;
		sample_rate_ = sr;
		window_ = 0; /* force a reset in set_params */
		set_params(params_);
	}

	double sample_rate() const { return sample_rate_; }

	/* Real-time safe (no allocation). Resets the delay line only if the
	 * lookahead length changes. */
	void set_params(const Params &in)
	{
		Params p = in;
		p.threshold_db = clamp(p.threshold_db, kThresholdMinDb, kThresholdMaxDb);
		p.ceiling_db = clamp(p.ceiling_db, kCeilingMinDb, kCeilingMaxDb);
		p.release_ms = clamp(p.release_ms, kReleaseMinMs, kReleaseMaxMs);
		p.lookahead_ms = clamp(p.lookahead_ms, 0.0, kLookaheadMaxMs);
		params_ = p;

		input_gain_ = db_to_lin(-p.threshold_db);
		ceiling_ = db_to_lin(p.ceiling_db);
		release_coef_ = time_coef(p.release_ms);
		release_fast_coef_ = time_coef(p.release_ms * kAutoFastScale);
		release_slow_coef_ = time_coef(p.release_ms * kAutoSlowScale);
		avg_coef_ = time_coef(kAutoAvgMs);

		size_t window = window_for(sample_rate_, p.lookahead_ms);
		if (window != window_) {
			window_ = window;
			reset();
		}
	}

	const Params &params() const { return params_; }

	/* latency in samples introduced by the lookahead */
	int latency() const { return (int)(window_ - 1); }

	static size_t window_for(double sample_rate, double lookahead_ms)
	{
		lookahead_ms = clamp(lookahead_ms, 0.0, kLookaheadMaxMs);
		size_t delay = (size_t)(sample_rate * lookahead_ms / 1000.0 + 0.5);
		size_t window = delay + 1;
		return window > kMaxWindow ? kMaxWindow : window;
	}

	void reset()
	{
		std::memset(delay_, 0, sizeof(delay_));
		delay_pos_ = 0;
		dq_head_ = dq_count_ = 0;
		sample_index_ = 0;
		for (size_t i = 0; i < window_; i++)
			avg_buf_[i] = 1.0f;
		avg_pos_ = 0;
		avg_sum_ = (double)window_;
		gain_ = 1.0f;
		avg_gain_ = 1.0f;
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

		const size_t delay_len = window_ - 1;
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

			float required = peak > ceiling_ ? ceiling_ / peak : 1.0f;
			float target = average_push(min_push(required));

			if (target < gain_) {
				gain_ = target;
			} else {
				float coef = release_coefficient();
				gain_ = target + coef * (gain_ - target);
			}
			avg_gain_ = gain_ + avg_coef_ * (avg_gain_ - gain_);
			if (gain_ < block_gain)
				block_gain = gain_;

			const float g = gain_ * input_gain_;

			for (int c = 0; c < channels; c++) {
				float y;
				if (delay_len > 0) {
					y = delay_[c][delay_pos_];
					delay_[c][delay_pos_] = x[c];
				} else {
					y = x[c];
				}
				y *= g;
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

			if (delay_len > 0 && ++delay_pos_ >= delay_len)
				delay_pos_ = 0;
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

	/* sliding window minimum, O(1) amortised (monotonic deque) */
	float min_push(float v)
	{
		const uint64_t idx = sample_index_++;

		while (dq_count_ > 0) {
			size_t back = (dq_head_ + dq_count_ - 1) % kMaxWindow;
			if (dq_val_[back] < v)
				break;
			dq_count_--;
		}
		size_t pos = (dq_head_ + dq_count_) % kMaxWindow;
		dq_val_[pos] = v;
		dq_idx_[pos] = idx;
		dq_count_++;

		while (dq_idx_[dq_head_] + window_ <= idx) {
			dq_head_ = (dq_head_ + 1) % kMaxWindow;
			dq_count_--;
		}
		return dq_val_[dq_head_];
	}

	float average_push(float v)
	{
		avg_sum_ += (double)v - (double)avg_buf_[avg_pos_];
		avg_buf_[avg_pos_] = v;
		if (++avg_pos_ >= window_) {
			avg_pos_ = 0;
			double sum = 0.0; /* resync once per cycle: no drift */
			for (size_t i = 0; i < window_; i++)
				sum += avg_buf_[i];
			avg_sum_ = sum;
		}
		return (float)(avg_sum_ / (double)window_);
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
	size_t window_ = 1;

	float delay_[kMaxChannels][kMaxWindow] = {};
	size_t delay_pos_ = 0;

	float dq_val_[kMaxWindow] = {};
	uint64_t dq_idx_[kMaxWindow] = {};
	size_t dq_head_ = 0, dq_count_ = 0;
	uint64_t sample_index_ = 0;

	float avg_buf_[kMaxWindow] = {};
	size_t avg_pos_ = 0;
	double avg_sum_ = 1.0;

	float gain_ = 1.0f;
	float avg_gain_ = 1.0f;

	volatile float meter_in_ = 0.0f;
	volatile float meter_out_ = 0.0f;
	volatile float meter_gain_ = 1.0f;
};

} // namespace clearmax
