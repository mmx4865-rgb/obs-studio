/******************************************************************************
    Lock-free stereo ring + clock-following reader (same algorithm as VoxDSP).
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

/* One writer (the source's audio thread), one reader (the device thread). */
class ClockRing {
public:
	static constexpr size_t FRAMES = 1 << 14;

	void write(const float *const *planes, size_t channels, size_t frames, uint32_t rate)
	{
		const uint64_t wp = write_pos.load(std::memory_order_relaxed);
		for (size_t i = 0; i < frames; i++) {
			const size_t at = (size_t)((wp + i) & (FRAMES - 1)) * 2;
			const float l = planes[0] ? planes[0][i] : 0.0f;
			const float r = channels > 1 && planes[1] ? planes[1][i] : l;
			data[at] = l;
			data[at + 1] = r;
		}
		src_rate.store(rate, std::memory_order_relaxed);
		write_pos.store(wp + frames, std::memory_order_release);
		alive.store(now_ms(), std::memory_order_relaxed);
	}

	static uint64_t now_ms()
	{
		using namespace std::chrono;
		return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
	}

	std::atomic<uint64_t> write_pos{0};
	std::atomic<uint32_t> src_rate{0};
	std::atomic<uint64_t> alive{0};
	float data[FRAMES * 2] = {};
};

/* Reads the ring at the device rate, following the writer's clock: the fill level is held near a
 * small target by nudging the conversion ratio (+-0.5 %). Cubic interpolation. */
class ClockReader {
public:
	double margin = 64.0;
	double fill = 0.0;
	uint64_t underruns = 0;

	void reset()
	{
		const double m = margin;
		*this = ClockReader();
		margin = m;
	}

	/* Fill `out` (stereo interleaved, n frames at dst_rate). False = no live writer (silence). */
	bool read(const ClockRing &ring, float *out, size_t n, uint32_t dst_rate)
	{
		const uint32_t rate = ring.src_rate.load(std::memory_order_relaxed);
		const uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
		const uint64_t alive = ring.alive.load(std::memory_order_relaxed); /* before now(): no wrap */
		const uint64_t now = ClockRing::now_ms();
		if (!rate || !wp || (now > alive && now - alive > 300)) {
			std::memset(out, 0, n * 2 * sizeof(float));
			synced = false;
			last_wp = 0;
			return false;
		}
		const double base = (double)rate / (double)dst_rate;
		double delta = last_wp ? (double)(wp - last_wp) : (double)std::min<uint64_t>(wp, 1024);
		delta = std::min(delta, 4096.0);
		last_wp = wp;
		burst = delta > burst ? delta : burst * 0.9995 + delta * 0.0005;
		const double need = (double)n * base;
		const double target = std::clamp(burst + need + margin, 16.0, (double)ClockRing::FRAMES / 2);

		if (synced && wp < last_seen_wp) /* writer restarted its ring */
			synced = false;
		last_seen_wp = wp;
		if (!synced) {
			if ((double)wp < target + 1.0) {
				std::memset(out, 0, n * 2 * sizeof(float));
				return true;
			}
			pos = wp - (uint64_t)target;
			frac = integ = 0.0;
			synced = true;
		}
		double avail = (double)wp - ((double)pos + frac);
		if (avail > ClockRing::FRAMES * 0.75 || avail > target * 2.0 + 256.0) {
			pos = wp - (uint64_t)target;
			frac = integ = 0.0;
			avail = target;
		}
		fill = avail;
		if (avail < need + 2.0) {
			std::memset(out, 0, n * 2 * sizeof(float));
			underruns++;
			burst = std::max(burst, need * 2.0); /* keep more in reserve after a stall */
			return true;
		}
		const double err = (avail - target) / target;
		integ = std::clamp(integ + err * 0.0005, -0.004, 0.004);
		const double step = base * (1.0 + std::clamp(err * 0.002 + integ, -0.005, 0.005));
		for (size_t i = 0; i < n; i++) {
			const float t = (float)frac;
			for (int c = 0; c < 2; c++) {
				const float y0 = sample(ring, pos - 1, c), y1 = sample(ring, pos, c);
				const float y2 = sample(ring, pos + 1, c), y3 = sample(ring, pos + 2, c);
				const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
				const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
				const float cc = -0.5f * y0 + 0.5f * y2;
				out[i * 2 + c] = ((a * t + b) * t + cc) * t + y1;
			}
			frac += step;
			const double adv = (double)(uint64_t)frac;
			pos += (uint64_t)adv;
			frac -= adv;
		}
		return true;
	}

private:
	static float sample(const ClockRing &r, uint64_t p, int c)
	{
		return r.data[(size_t)(p & (ClockRing::FRAMES - 1)) * 2 + c];
	}
	uint64_t pos = 0, last_wp = 0, last_seen_wp = 0;
	double frac = 0.0, integ = 0.0, burst = 0.0;
	bool synced = false;
};
