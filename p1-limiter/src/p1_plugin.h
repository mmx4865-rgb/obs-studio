/*
 * P1 LIMITER - VST2 plugin object
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field" /* VeSTige VstEvents */
#endif
#include "aeffectx.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
#include "p1_dsp.h"
#include "p1_params.h"
#include "p1_view.h"

namespace p1 {

class Editor;

class Plugin : public EditorHost {
public:
	explicit Plugin(audioMasterCallback host);
	~Plugin() override;

	AEffect *effect() { return &effect_; }
	static Plugin *from(AEffect *e) { return e ? static_cast<Plugin *>(e->ptr3) : nullptr; }

	/* ViewHost (may be called from an editor thread) */
	float get_param(int id) const override;
	void begin_edit(int id) override;
	void set_param_from_gui(int id, float norm) override;
	void end_edit(int id) override;

	void set_param(int id, float norm);
	void take_meters(float &in_peak, float &out_peak, float &min_gain) override
	{
		dsp_->take_meters(in_peak, out_peak, min_gain);
	}

	/* host notifications from editors that run on their own thread are
	 * queued here and sent from the host's thread (effEditIdle / idle) */
	void set_queue_host_calls(bool queue) override { queue_host_calls_ = queue; }
	void flush_host_calls() override;

	intptr_t dispatch(int opcode, int index, intptr_t value, void *ptr, float opt);
	void process_replacing(float **in, float **out, int frames);
	void process_accumulating(float **in, float **out, int frames);

private:
	struct HostCall {
		int32_t opcode;
		int32_t index;
		float value;
	};
	void host_call(int32_t opcode, int32_t index, float value);
	void apply_params_if_dirty();

	AEffect effect_;
	audioMasterCallback host_;
	Limiter *dsp_;

	std::atomic<float> params_[kNumParams];
	std::atomic<bool> dirty_{true};

	Editor *editor_ = nullptr;

	std::atomic<bool> queue_host_calls_{false};
	std::mutex host_calls_mutex_;
	std::vector<HostCall> host_calls_;

	float scratch_[kMaxChannels][1024];
};

} // namespace p1
