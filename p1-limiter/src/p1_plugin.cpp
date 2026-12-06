/*
 * P1 LIMITER - VST 2.4 compatible entry point
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Built on the GPL "VeSTige" header (aeffectx.h), no proprietary SDK.
 * Loads in OBS (VST 2.x filter) and in DAWs that host VST2 (REAPER, ...).
 */

#include "p1_plugin.h"
#include "p1_editor.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#if defined(_WIN32)
#define P1_EXPORT extern "C" __declspec(dllexport)
#else
#define P1_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace p1 {

/* VST2 opcodes missing from VeSTige */
static const int kEffGetTailSize = 52;

static void copy_str(void *dst, const char *src, size_t max)
{
	if (!dst)
		return;
	char *d = static_cast<char *>(dst);
	size_t n = std::strlen(src);
	if (n >= max)
		n = max - 1;
	std::memcpy(d, src, n);
	d[n] = '\0';
}

/* ---- AEffect trampolines -------------------------------------------- */

static intptr_t vst_dispatcher(AEffect *e, int opcode, int index, intptr_t value, void *ptr, float opt)
{
	Plugin *p = Plugin::from(e);
	if (!p)
		return 0;
	if (opcode == effClose) {
		delete p;
		return 1;
	}
	return p->dispatch(opcode, index, value, ptr, opt);
}

static void vst_process(AEffect *e, float **in, float **out, int frames)
{
	if (Plugin *p = Plugin::from(e))
		p->process_accumulating(in, out, frames);
}

static void vst_process_replacing(AEffect *e, float **in, float **out, int frames)
{
	if (Plugin *p = Plugin::from(e))
		p->process_replacing(in, out, frames);
}

static void vst_set_parameter(AEffect *e, int index, float value)
{
	if (Plugin *p = Plugin::from(e))
		p->set_param(index, value);
}

static float vst_get_parameter(AEffect *e, int index)
{
	Plugin *p = Plugin::from(e);
	return p ? p->get_param(index) : 0.0f;
}

/* ---- Plugin ----------------------------------------------------------- */

Plugin::Plugin(audioMasterCallback host) : host_(host)
{
	std::memset(&effect_, 0, sizeof(effect_));
	std::memset(scratch_, 0, sizeof(scratch_));
	for (int i = 0; i < kNumParams; i++)
		params_[i].store(param_default(i));

	dsp_ = new Limiter();

	effect_.magic = kEffectMagic;
	effect_.dispatcher = vst_dispatcher;
	effect_.process = vst_process;
	effect_.setParameter = vst_set_parameter;
	effect_.getParameter = vst_get_parameter;
	effect_.processReplacing = vst_process_replacing;
	effect_.numPrograms = 1;
	effect_.numParams = kNumParams;
	effect_.numInputs = kMaxChannels;
	effect_.numOutputs = kMaxChannels;
	effect_.flags = effFlagsCanReplacing;
#if P1_HAS_EDITOR
	effect_.flags |= effFlagsHasEditor;
#endif
	effect_.initialDelay = 0; /* zero latency */
	effect_.unkown_float = 1.0f;
	effect_.ptr3 = this; /* AEffect::object */
	effect_.uniqueID = CCONST('P', '1', 'L', 'm');
	effect_.version = P1_VERSION;

	apply_params_if_dirty();
	dsp_->snap_smoothing();
}

Plugin::~Plugin()
{
#if P1_HAS_EDITOR
	delete editor_;
#endif
	delete dsp_;
	effect_.ptr3 = nullptr;
}

float Plugin::get_param(int id) const
{
	return (id >= 0 && id < kNumParams) ? params_[id].load() : 0.0f;
}

void Plugin::set_param(int id, float norm)
{
	if (id < 0 || id >= kNumParams)
		return;
	params_[id].store((float)clamp01(norm));
	dirty_.store(true);
}

void Plugin::host_call(int32_t opcode, int32_t index, float value)
{
	if (!host_)
		return;
	if (queue_host_calls_) {
		std::lock_guard<std::mutex> lock(host_calls_mutex_);
		if (host_calls_.size() < 4096)
			host_calls_.push_back({opcode, index, value});
		return;
	}
	host_(&effect_, opcode, index, 0, nullptr, value);
}

void Plugin::flush_host_calls()
{
	std::vector<HostCall> calls;
	{
		std::lock_guard<std::mutex> lock(host_calls_mutex_);
		calls.swap(host_calls_);
	}
	if (!host_)
		return;
	for (const HostCall &c : calls)
		host_(&effect_, c.opcode, c.index, 0, nullptr, c.value);
}

void Plugin::begin_edit(int id)
{
	host_call(audioMasterBeginEdit, id, 0.0f);
}

void Plugin::set_param_from_gui(int id, float norm)
{
	set_param(id, norm);
	host_call(audioMasterAutomate, id, get_param(id));
}

void Plugin::end_edit(int id)
{
	host_call(audioMasterEndEdit, id, 0.0f);
}

void Plugin::apply_params_if_dirty()
{
	if (!dirty_.exchange(false))
		return;
	float norm[kNumParams];
	for (int i = 0; i < kNumParams; i++)
		norm[i] = get_param(i);
	dsp_->set_params(params_from_normalized(norm));
}

void Plugin::process_replacing(float **in, float **out, int frames)
{
	if (!in || !out || frames <= 0)
		return;
	apply_params_if_dirty();
	dsp_->process(in, out, kMaxChannels, frames);
}

void Plugin::process_accumulating(float **in, float **out, int frames)
{
	if (!in || !out || frames <= 0)
		return;
	apply_params_if_dirty();
	for (int done = 0; done < frames;) {
		int n = frames - done;
		if (n > 1024)
			n = 1024;
		const float *src[kMaxChannels];
		float *dst[kMaxChannels];
		for (int c = 0; c < kMaxChannels; c++) {
			src[c] = in[c] ? in[c] + done : nullptr;
			dst[c] = scratch_[c];
		}
		dsp_->process(src, dst, kMaxChannels, n);
		for (int c = 0; c < kMaxChannels; c++)
			if (out[c])
				for (int i = 0; i < n; i++)
					out[c][done + i] += scratch_[c][i];
		done += n;
	}
}

intptr_t Plugin::dispatch(int opcode, int index, intptr_t value, void *ptr, float opt)
{
	switch (opcode) {
	case effOpen:
	case effSetProgram:
	case effGetProgram:
	case effSetBlockSize:
		return 0;

	case effGetProgramName:
	case effGetProgramNameIndexed:
		copy_str(ptr, "Default", 24);
		return 1;

	case effGetParamLabel:
		copy_str(ptr, param_unit(index), 8);
		return 0;

	case effGetParamDisplay: {
		char buf[32];
		param_display(index, get_param(index), buf, sizeof(buf));
		copy_str(ptr, buf, 8);
		return 0;
	}

	case effGetParamName:
		copy_str(ptr, param_name(index), 8);
		return 0;

	case effCanBeAutomated:
		return (index >= 0 && index < kNumParams) ? 1 : 0;

	case effSetSampleRate:
		if (opt >= (float)kMinSampleRate && opt <= (float)kMaxSampleRate) {
			dsp_->set_sample_rate(opt);
			dirty_.store(true);
			apply_params_if_dirty();
			dsp_->snap_smoothing();
		}
		return 0;

	case effMainsChanged:
		if (value) { /* resume */
			apply_params_if_dirty();
			dsp_->reset();
		}
		return 0;

	case effGetEffectName:
		copy_str(ptr, P1_NAME, 32);
		return 1;
	case effGetVendorString:
		copy_str(ptr, P1_VENDOR, 64);
		return 1;
	case effGetProductString:
		copy_str(ptr, P1_NAME, 64);
		return 1;
	case effGetVendorVersion:
		return P1_VERSION;
	case effGetVstVersion:
		return 2400;
	case effGetPlugCategory:
		return kPlugCategMastering;

	case effCanDo:
		if (ptr) {
			const char *s = static_cast<const char *>(ptr);
			if (!std::strcmp(s, "plugAsChannelInsert") || !std::strcmp(s, "plugAsSend") ||
			    !std::strcmp(s, "2in2out") || !std::strcmp(s, "1in1out"))
				return 1;
		}
		return -1;

	case kEffGetTailSize:
		return 1; /* no tail */

	case effIdle:
		flush_host_calls();
		return 0;

#if P1_HAS_EDITOR
	case effEditGetRect:
		if (!ptr)
			return 0;
		if (!editor_)
			editor_ = new (std::nothrow) Editor(this);
		if (!editor_)
			return 0;
		*static_cast<void **>(ptr) = editor_->rect();
		return 1;

	case effEditOpen:
		if (!editor_)
			editor_ = new (std::nothrow) Editor(this);
		return (editor_ && editor_->open(ptr)) ? 1 : 0;

	case effEditClose:
		if (editor_)
			editor_->close();
		flush_host_calls();
		return 1;

	case effEditIdle:
		if (editor_)
			editor_->idle();
		flush_host_calls();
		return 0;
#endif

	default:
		return 0;
	}
}

} // namespace p1

P1_EXPORT AEffect *VSTPluginMain(audioMasterCallback host)
{
	if (!host)
		return nullptr;
	if (host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0f) == 0)
		return nullptr;
	p1::Plugin *p = new (std::nothrow) p1::Plugin(host);
	return p ? p->effect() : nullptr;
}

#if defined(__APPLE__)
/* entry point name used by VST 2.3 era macOS hosts */
P1_EXPORT AEffect *main_macho(audioMasterCallback host)
{
	return VSTPluginMain(host);
}
#endif
