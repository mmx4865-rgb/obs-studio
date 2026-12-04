/*
 * P1 LIMITER - parameter definitions (normalized 0..1 <-> plain values)
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Same ranges as the original P1 LIMITER:
 *   THRESHOLD  -24 .. 0 dB      default -6     linear
 *   CEILING    -12 .. 0 dB      default -1     linear
 *   RELEASE     10 .. 1000 ms   default 50     skewed (JUCE skew 0.4)
 *   AUTO RELEASE  off / on      default on
 */

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdio>

#include "p1_dsp.h"

#define P1_NAME "P1 LIMITER"
#define P1_VENDOR "PULSE"
#define P1_VERSION 1000 /* 1.0.0 */
#define P1_VERSION_STR "1.0.0"

namespace p1 {

enum ParamId { kParamThreshold = 0, kParamCeiling, kParamRelease, kParamAutoRelease, kNumParams };

constexpr double kReleaseSkew = 0.4;

inline double clamp01(double v)
{
	if (!(v >= 0.0))
		return 0.0;
	return v > 1.0 ? 1.0 : v;
}

inline double param_to_plain(int id, double norm)
{
	const double v = clamp01(norm);
	switch (id) {
	case kParamThreshold:
		return kThresholdMinDb + v * (kThresholdMaxDb - kThresholdMinDb);
	case kParamCeiling:
		return kCeilingMinDb + v * (kCeilingMaxDb - kCeilingMinDb);
	case kParamRelease:
		return kReleaseMinMs + (kReleaseMaxMs - kReleaseMinMs) * std::pow(v, 1.0 / kReleaseSkew);
	case kParamAutoRelease:
		return v >= 0.5 ? 1.0 : 0.0;
	default:
		return 0.0;
	}
}

inline float plain_to_param(int id, double plain)
{
	double v = 0.0;
	switch (id) {
	case kParamThreshold:
		v = (plain - kThresholdMinDb) / (kThresholdMaxDb - kThresholdMinDb);
		break;
	case kParamCeiling:
		v = (plain - kCeilingMinDb) / (kCeilingMaxDb - kCeilingMinDb);
		break;
	case kParamRelease:
		v = (plain - kReleaseMinMs) / (kReleaseMaxMs - kReleaseMinMs);
		v = v > 0.0 ? std::pow(v, kReleaseSkew) : 0.0;
		break;
	case kParamAutoRelease:
		v = plain >= 0.5 ? 1.0 : 0.0;
		break;
	default:
		break;
	}
	return (float)clamp01(v);
}

inline float param_default(int id)
{
	static const double defaults[kNumParams] = {-6.0, -1.0, 50.0, 1.0};
	return (id >= 0 && id < kNumParams) ? plain_to_param(id, defaults[id]) : 0.0f;
}

/* VST2 short names (<= 7 chars + terminator) */
inline const char *param_name(int id)
{
	static const char *names[kNumParams] = {"Thresh", "Ceiling", "Release", "AutoRel"};
	return (id >= 0 && id < kNumParams) ? names[id] : "";
}

inline const char *param_label(int id) /* GUI caption */
{
	static const char *names[kNumParams] = {"THRESHOLD", "CEILING", "RELEASE", "AUTO RELEASE"};
	return (id >= 0 && id < kNumParams) ? names[id] : "";
}

inline const char *param_unit(int id)
{
	switch (id) {
	case kParamThreshold:
	case kParamCeiling:
		return "dB";
	case kParamRelease:
		return "ms";
	default:
		return "";
	}
}

inline void param_display(int id, double norm, char *buf, size_t size)
{
	if (!buf || size == 0)
		return;
	const double v = param_to_plain(id, norm);
	switch (id) {
	case kParamThreshold:
	case kParamCeiling:
		std::snprintf(buf, size, "%.1f", std::fabs(v) < 0.05 ? 0.0 : v);
		break;
	case kParamRelease:
		std::snprintf(buf, size, "%.0f", v);
		break;
	case kParamAutoRelease:
		std::snprintf(buf, size, "%s", v >= 0.5 ? "On" : "Off");
		break;
	default:
		buf[0] = '\0';
	}
}

inline Params params_from_normalized(const float *norm)
{
	Params p;
	p.threshold_db = param_to_plain(kParamThreshold, norm[kParamThreshold]);
	p.ceiling_db = param_to_plain(kParamCeiling, norm[kParamCeiling]);
	p.release_ms = param_to_plain(kParamRelease, norm[kParamRelease]);
	p.auto_release = param_to_plain(kParamAutoRelease, norm[kParamAutoRelease]) >= 0.5;
	return p;
}

} // namespace p1
