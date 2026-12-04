/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <atomic>
#include <cstdint>

#include "aeffectx.h"
#include "clearmax_dsp.h"

#define CLEARMAX_NAME "ClearMax"
#define CLEARMAX_VENDOR "ClearMax Project"
#define CLEARMAX_VERSION 1000 /* 1.0.0 */
#define CLEARMAX_VERSION_STR "1.0.0"

namespace clearmax {

enum ParamId {
	kParamThreshold = 0,
	kParamCeiling,
	kParamRelease,
	kParamAutoRelease,
	kParamLookahead,
	kNumParams
};

/* normalized (0..1) <-> plain value conversion */
double param_to_plain(int id, float norm);
float plain_to_param(int id, double plain);
float param_default(int id);
const char *param_name(int id);       /* short (<= 7 chars), VST2 limit */
const char *param_long_name(int id);  /* for the GUI */
const char *param_unit(int id);
void param_display(int id, float norm, char *buf, size_t size);

class Editor;

class Plugin {
public:
	explicit Plugin(audioMasterCallback host);
	~Plugin();

	AEffect *effect() { return &effect_; }
	static Plugin *from(AEffect *e) { return e ? static_cast<Plugin *>(e->ptr3) : nullptr; }

	float get_param(int id) const;
	void set_param(int id, float norm);

	/* called by the GUI: tells the host about the change (automation) */
	void begin_edit(int id);
	void set_param_from_gui(int id, float norm);
	void end_edit(int id);

	void take_meters(float &in_peak, float &out_peak, float &min_gain) { dsp_->take_meters(in_peak, out_peak, min_gain); }

	intptr_t dispatch(int opcode, int index, intptr_t value, void *ptr, float opt);
	void process_replacing(float **in, float **out, int frames);
	void process_accumulating(float **in, float **out, int frames);

private:
	void apply_params_if_dirty();
	void update_latency();

	AEffect effect_;
	audioMasterCallback host_;
	Limiter *dsp_;

	std::atomic<float> params_[kNumParams];
	std::atomic<bool> dirty_{true};

	double sample_rate_ = 48000.0;
	Editor *editor_ = nullptr;

	float scratch_[kMaxChannels][1024];
};

} // namespace clearmax
