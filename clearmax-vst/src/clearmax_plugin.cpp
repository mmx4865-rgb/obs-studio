/*
 * ClearMax - free brickwall limiter / loudness maximizer
 * Copyright (C) 2026 ClearMax contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * VST 2.4 compatible entry point, built on the GPL "VeSTige" header
 * (aeffectx.h) so no proprietary SDK is needed.
 */

#include "clearmax_plugin.h"
#include "clearmax_editor.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#if defined(_WIN32)
#define CLEARMAX_EXPORT extern "C" __declspec(dllexport)
#else
#define CLEARMAX_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace clearmax {

/* ---- VST2 constants missing from VeSTige ------------------------------ */

static const int kEffGetTailSize = 52;
static const int kEffGetParameterProperties = 56;

/* ---- parameters ---------------------------------------------------- */

static const double kDefaults[kNumParams] = {
	-6.0, /* threshold dB */
	-1.0, /* ceiling dB */
	50.0, /* release ms */
	1.0,  /* auto release on */
	2.0,  /* lookahead ms */
};

static double clamp01(double v)
{
	if (!(v >= 0.0))
		return 0.0;
	return v > 1.0 ? 1.0 : v;
}

double param_to_plain(int id, float norm)
{
	const double v = clamp01(norm);
	switch (id) {
	case kParamThreshold:
		return kThresholdMinDb + v * (kThresholdMaxDb - kThresholdMinDb);
	case kParamCeiling:
		return kCeilingMinDb + v * (kCeilingMaxDb - kCeilingMinDb);
	case kParamRelease: /* logarithmic 1..1000 ms */
		return kReleaseMinMs * std::pow(kReleaseMaxMs / kReleaseMinMs, v);
	case kParamAutoRelease:
		return v >= 0.5 ? 1.0 : 0.0;
	case kParamLookahead:
		return v * kLookaheadMaxMs;
	default:
		return 0.0;
	}
}

float plain_to_param(int id, double plain)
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
		v = plain > kReleaseMinMs ? std::log(plain / kReleaseMinMs) / std::log(kReleaseMaxMs / kReleaseMinMs)
					  : 0.0;
		break;
	case kParamAutoRelease:
		v = plain >= 0.5 ? 1.0 : 0.0;
		break;
	case kParamLookahead:
		v = plain / kLookaheadMaxMs;
		break;
	default:
		break;
	}
	return (float)clamp01(v);
}

float param_default(int id)
{
	if (id < 0 || id >= kNumParams)
		return 0.0f;
	return plain_to_param(id, kDefaults[id]);
}

const char *param_name(int id)
{
	static const char *names[kNumParams] = {"Thresh", "Ceiling", "Release", "AutoRel", "Lookahd"};
	return (id >= 0 && id < kNumParams) ? names[id] : "";
}

const char *param_long_name(int id)
{
	static const char *names[kNumParams] = {"Threshold", "Ceiling", "Release", "Auto Release", "Lookahead"};
	return (id >= 0 && id < kNumParams) ? names[id] : "";
}

const char *param_unit(int id)
{
	switch (id) {
	case kParamThreshold:
	case kParamCeiling:
		return "dB";
	case kParamRelease:
	case kParamLookahead:
		return "ms";
	default:
		return "";
	}
}

void param_display(int id, float norm, char *buf, size_t size)
{
	if (!buf || size == 0)
		return;
	const double v = param_to_plain(id, norm);
	switch (id) {
	case kParamThreshold:
	case kParamCeiling:
		snprintf(buf, size, "%.1f", v);
		break;
	case kParamRelease:
		snprintf(buf, size, v < 10.0 ? "%.1f" : "%.0f", v);
		break;
	case kParamAutoRelease:
		snprintf(buf, size, "%s", v >= 0.5 ? "On" : "Off");
		break;
	case kParamLookahead:
		snprintf(buf, size, "%.1f", v);
		break;
	default:
		buf[0] = '\0';
	}
}

/* copy a string into a host buffer of (spec) length `max` incl. the 0 */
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
#if CLEARMAX_HAS_EDITOR
	effect_.flags |= effFlagsHasEditor;
#endif
	effect_.unkown_float = 1.0f;
	effect_.ptr3 = this; /* AEffect::object */
	effect_.uniqueID = CCONST('C', 'l', 'M', 'x');
	effect_.version = CLEARMAX_VERSION;

	apply_params_if_dirty();
	update_latency();
}

Plugin::~Plugin()
{
#if CLEARMAX_HAS_EDITOR
	delete editor_;
#endif
	delete dsp_;
	effect_.ptr3 = nullptr;
}

float Plugin::get_param(int id) const
{
	if (id < 0 || id >= kNumParams)
		return 0.0f;
	return params_[id].load();
}

void Plugin::set_param(int id, float norm)
{
	if (id < 0 || id >= kNumParams)
		return;
	params_[id].store((float)clamp01(norm));
	dirty_.store(true);
	if (id == kParamLookahead)
		update_latency();
}

void Plugin::begin_edit(int id)
{
	if (host_)
		host_(&effect_, audioMasterBeginEdit, id, 0, nullptr, 0.0f);
}

void Plugin::set_param_from_gui(int id, float norm)
{
	set_param(id, norm);
	if (host_)
		host_(&effect_, audioMasterAutomate, id, 0, nullptr, get_param(id));
}

void Plugin::end_edit(int id)
{
	if (host_)
		host_(&effect_, audioMasterEndEdit, id, 0, nullptr, 0.0f);
}

void Plugin::update_latency()
{
	size_t window = Limiter::window_for(sample_rate_, param_to_plain(kParamLookahead, get_param(kParamLookahead)));
	effect_.initialDelay = (int)(window - 1);
}

void Plugin::apply_params_if_dirty()
{
	if (!dirty_.exchange(false))
		return;

	Params p;
	p.threshold_db = param_to_plain(kParamThreshold, get_param(kParamThreshold));
	p.ceiling_db = param_to_plain(kParamCeiling, get_param(kParamCeiling));
	p.release_ms = param_to_plain(kParamRelease, get_param(kParamRelease));
	p.auto_release = param_to_plain(kParamAutoRelease, get_param(kParamAutoRelease)) >= 0.5;
	p.lookahead_ms = param_to_plain(kParamLookahead, get_param(kParamLookahead));
	dsp_->set_params(p);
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

	int done = 0;
	while (done < frames) {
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
		for (int c = 0; c < kMaxChannels; c++) {
			if (!out[c])
				continue;
			for (int i = 0; i < n; i++)
				out[c][done + i] += scratch_[c][i];
		}
		done += n;
	}
}

intptr_t Plugin::dispatch(int opcode, int index, intptr_t value, void *ptr, float opt)
{
	switch (opcode) {
	case effOpen:
		return 0;

	case effSetProgram:
	case effGetProgram:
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
		if (opt >= 8000.0f && opt <= (float)kMaxSampleRate) {
			sample_rate_ = opt;
			dsp_->set_sample_rate(opt);
			dirty_.store(true);
			apply_params_if_dirty();
			update_latency();
		}
		return 0;

	case effSetBlockSize:
		return 0;

	case effMainsChanged:
		if (value) /* resume */
			dsp_->reset();
		return 0;

	case effGetEffectName:
		copy_str(ptr, CLEARMAX_NAME, 32);
		return 1;
	case effGetVendorString:
		copy_str(ptr, CLEARMAX_VENDOR, 64);
		return 1;
	case effGetProductString:
		copy_str(ptr, CLEARMAX_NAME " Limiter", 64);
		return 1;
	case effGetVendorVersion:
		return CLEARMAX_VERSION;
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
		return effect_.initialDelay + 1;

	case kEffGetParameterProperties:
		return 0;

#if CLEARMAX_HAS_EDITOR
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
		return 1;

	case effEditIdle:
		if (editor_)
			editor_->idle();
		return 0;
#endif

	default:
		return 0;
	}
}

} // namespace clearmax

/* ---- exported entry point -------------------------------------------- */

CLEARMAX_EXPORT AEffect *VSTPluginMain(audioMasterCallback host)
{
	if (!host)
		return nullptr;
	/* host must at least answer the version query */
	if (host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0f) == 0)
		return nullptr;

	clearmax::Plugin *p = new (std::nothrow) clearmax::Plugin(host);
	return p ? p->effect() : nullptr;
}
