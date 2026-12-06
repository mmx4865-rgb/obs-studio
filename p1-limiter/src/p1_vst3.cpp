/*
 * P1 LIMITER - VST3 entry point
 * Copyright (C) 2026 PULSE
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Built on Steinberg's VST3 C API header (src/vst3/vst3_c_api.h, BSD-style
 * license, see src/vst3/LICENSE.txt); no C++ SDK is needed.
 *
 * One object implements IComponent + IAudioProcessor + IEditController
 * (a "single component effect"), so processor and GUI share the same
 * parameter store. The DSP, parameter mapping and editor are the same
 * code as the VST2 build.
 */

#include "vst3/vst3_c_api.h"

#include "p1_dsp.h"
#include "p1_editor.h"
#include "p1_params.h"
#include "p1_view.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#if defined(_WIN32)
#define P1_EXPORT extern "C" __declspec(dllexport)
#else
#define P1_EXPORT extern "C" __attribute__((visibility("default")))
#endif

/* Interface methods use the platform's COM calling convention. On x64 and
 * on Linux that is the default one, which lets the vtables below be filled
 * with plain captureless lambdas. 32-bit Windows (__stdcall) is not built. */
#if defined(_WIN32) && !defined(_WIN64)
#error "P1 LIMITER VST3: 32-bit Windows is not supported"
#endif
#define CALL

namespace p1 {
namespace vst3 {

typedef Steinberg_tresult tresult;
typedef Steinberg_uint32 u32;

/* class id of the P1 LIMITER effect: "P1LmPULSE-limit1" */
static const Steinberg_TUID kClassId = SMTG_INLINE_UID(0x50314C6D, 0x50554C53, 0x452D6C69, 0x6D697431);

static bool same_id(const void *a, const void *b)
{
	return a && b && std::memcmp(a, b, sizeof(Steinberg_TUID)) == 0;
}

static void copy_ascii(char *dst, const char *src, size_t size)
{
	size_t n = std::strlen(src);
	if (n >= size)
		n = size - 1;
	std::memcpy(dst, src, n);
	dst[n] = '\0';
}

static void copy_utf16(Steinberg_char16 *dst, const char *src, size_t size)
{
	size_t i = 0;
	for (; src[i] && i + 1 < size; i++)
		dst[i] = (Steinberg_char16)(unsigned char)src[i];
	dst[i] = 0;
}

static void utf16_to_ascii(const Steinberg_char16 *src, char *dst, size_t size)
{
	size_t i = 0;
	for (; src && src[i] && i + 1 < size; i++)
		dst[i] = (src[i] < 128) ? (char)src[i] : '?';
	dst[i] = '\0';
}

/* An interface pointer handed to the host: the vtable pointer followed by
 * a back pointer to the C++ object that owns it. */
template<typename Vtbl, typename Owner> struct Iface {
	const Vtbl *vtbl;
	Owner *owner;
	static Owner *of(void *self) { return static_cast<Iface *>(self)->owner; }
};

/* ======================================================================
 *  The effect: IComponent, IAudioProcessor, IEditController
 * ==================================================================== */

class Effect : public EditorHost {
public:
	Effect();
	~Effect() override;

	u32 add_ref() { return ++refs_; }
	u32 release()
	{
		const u32 r = --refs_;
		if (r == 0)
			delete this;
		return r;
	}
	tresult query(const Steinberg_TUID iid, void **obj);

	/* EditorHost / ViewHost */
	float get_param(int id) const override
	{
		return (id >= 0 && id < kNumParams) ? params_[id].load() : 0.0f;
	}
	void begin_edit(int id) override { host_call(kBegin, id, 0.0); }
	void set_param_from_gui(int id, float norm) override
	{
		set_param(id, norm);
		host_call(kPerform, id, get_param(id));
	}
	void end_edit(int id) override { host_call(kEnd, id, 0.0); }
	void take_meters(float &in_peak, float &out_peak, float &min_gain) override
	{
		dsp_.take_meters(in_peak, out_peak, min_gain);
	}
	void set_queue_host_calls(bool queue) override { queue_host_calls_ = queue; }
	void flush_host_calls() override;

	void set_param(int id, double norm)
	{
		if (id < 0 || id >= kNumParams)
			return;
		params_[id].store((float)clamp01(norm));
		dirty_.store(true);
	}

	/* ---- IPluginBase / IComponent ---- */
	tresult initialize(Steinberg_FUnknown *) { return Steinberg_kResultOk; }
	tresult terminate();
	int32_t bus_count(int32_t type) const { return type == Steinberg_Vst_MediaTypes_kAudio ? 1 : 0; }
	tresult bus_info(int32_t type, int32_t dir, int32_t index, Steinberg_Vst_BusInfo *bus);
	tresult set_active(bool state);
	tresult set_state(Steinberg_IBStream *s);
	tresult get_state(Steinberg_IBStream *s);

	/* ---- IAudioProcessor ---- */
	tresult set_arrangements(Steinberg_Vst_SpeakerArrangement *in, int32_t nin,
				 Steinberg_Vst_SpeakerArrangement *out, int32_t nout);
	tresult get_arrangement(int32_t dir, int32_t index, Steinberg_Vst_SpeakerArrangement *arr);
	tresult setup_processing(Steinberg_Vst_ProcessSetup *setup);
	tresult process(Steinberg_Vst_ProcessData *data);

	/* ---- IEditController ---- */
	tresult param_info(int32_t index, Steinberg_Vst_ParameterInfo *info);
	tresult param_string(u32 id, double norm, Steinberg_Vst_TChar *out);
	tresult param_from_string(u32 id, const Steinberg_Vst_TChar *in, double *norm);
	tresult set_handler(Steinberg_Vst_IComponentHandler *h);
	Steinberg_IPlugView *create_view(const char *name);

	Iface<Steinberg_Vst_IComponentVtbl, Effect> component;
	Iface<Steinberg_Vst_IAudioProcessorVtbl, Effect> processor;
	Iface<Steinberg_Vst_IEditControllerVtbl, Effect> controller;

private:
	enum CallKind { kBegin, kPerform, kEnd };
	struct HostCall {
		CallKind kind;
		int32_t id;
		double value;
	};
	void host_call(CallKind kind, int32_t id, double value);
	void send(const HostCall &c);
	void apply_params_if_dirty()
	{
		if (!dirty_.exchange(false))
			return;
		float norm[kNumParams];
		for (int i = 0; i < kNumParams; i++)
			norm[i] = get_param(i);
		dsp_.set_params(params_from_normalized(norm));
	}

	std::atomic<u32> refs_{1};
	Limiter dsp_;
	std::atomic<float> params_[kNumParams];
	std::atomic<bool> dirty_{true};
	int channels_ = 2;
	double sample_rate_ = 48000.0;

	std::mutex handler_mutex_;
	Steinberg_Vst_IComponentHandler *handler_ = nullptr;
	std::atomic<bool> queue_host_calls_{false};
	std::mutex host_calls_mutex_;
	std::vector<HostCall> host_calls_;
};

/* ---- vtable trampolines ---------------------------------------------- */

template<typename I> static tresult CALL t_query(void *self, const Steinberg_TUID iid, void **obj)
{
	return I::of(self)->query(iid, obj);
}
template<typename I> static u32 CALL t_add_ref(void *self)
{
	return I::of(self)->add_ref();
}
template<typename I> static u32 CALL t_release(void *self)
{
	return I::of(self)->release();
}

typedef Iface<Steinberg_Vst_IComponentVtbl, Effect> CompI;
typedef Iface<Steinberg_Vst_IAudioProcessorVtbl, Effect> ProcI;
typedef Iface<Steinberg_Vst_IEditControllerVtbl, Effect> CtrlI;

static const Steinberg_Vst_IComponentVtbl kComponentVtbl = {
	t_query<CompI>,
	t_add_ref<CompI>,
	t_release<CompI>,
	/* initialize */ [](void *self, Steinberg_FUnknown *ctx) CALL -> tresult { return CompI::of(self)->initialize(ctx); },
	/* terminate */ [](void *self) CALL -> tresult { return CompI::of(self)->terminate(); },
	/* getControllerClassId: single component, no separate controller */
	[](void *, Steinberg_TUID) CALL -> tresult { return Steinberg_kNotImplemented; },
	/* setIoMode */ [](void *, Steinberg_Vst_IoMode) CALL -> tresult { return Steinberg_kNotImplemented; },
	/* getBusCount */
	[](void *self, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection) CALL -> Steinberg_int32 {
		return CompI::of(self)->bus_count(type);
	},
	/* getBusInfo */
	[](void *self, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection dir, Steinberg_int32 index,
	   Steinberg_Vst_BusInfo *bus) CALL -> tresult { return CompI::of(self)->bus_info(type, dir, index, bus); },
	/* getRoutingInfo */
	[](void *, Steinberg_Vst_RoutingInfo *, Steinberg_Vst_RoutingInfo *) CALL -> tresult {
		return Steinberg_kNotImplemented;
	},
	/* activateBus */
	[](void *self, Steinberg_Vst_MediaType type, Steinberg_Vst_BusDirection, Steinberg_int32 index,
	   Steinberg_TBool) CALL -> tresult {
		return (CompI::of(self)->bus_count(type) > index && index >= 0) ? Steinberg_kResultOk
										 : Steinberg_kInvalidArgument;
	},
	/* setActive */ [](void *self, Steinberg_TBool state) CALL -> tresult { return CompI::of(self)->set_active(state != 0); },
	/* setState */ [](void *self, Steinberg_IBStream *s) CALL -> tresult { return CompI::of(self)->set_state(s); },
	/* getState */ [](void *self, Steinberg_IBStream *s) CALL -> tresult { return CompI::of(self)->get_state(s); },
};

static const Steinberg_Vst_IAudioProcessorVtbl kProcessorVtbl = {
	t_query<ProcI>,
	t_add_ref<ProcI>,
	t_release<ProcI>,
	/* setBusArrangements */
	[](void *self, Steinberg_Vst_SpeakerArrangement *in, Steinberg_int32 nin, Steinberg_Vst_SpeakerArrangement *out,
	   Steinberg_int32 nout) CALL -> tresult { return ProcI::of(self)->set_arrangements(in, nin, out, nout); },
	/* getBusArrangement */
	[](void *self, Steinberg_Vst_BusDirection dir, Steinberg_int32 index, Steinberg_Vst_SpeakerArrangement *arr)
		CALL -> tresult { return ProcI::of(self)->get_arrangement(dir, index, arr); },
	/* canProcessSampleSize */
	[](void *, Steinberg_int32 size) CALL -> tresult {
		return size == Steinberg_Vst_SymbolicSampleSizes_kSample32 ? Steinberg_kResultOk : Steinberg_kResultFalse;
	},
	/* getLatencySamples: zero latency */ [](void *) CALL -> Steinberg_uint32 { return 0; },
	/* setupProcessing */
	[](void *self, Steinberg_Vst_ProcessSetup *setup) CALL -> tresult { return ProcI::of(self)->setup_processing(setup); },
	/* setProcessing */ [](void *, Steinberg_TBool) CALL -> tresult { return Steinberg_kResultOk; },
	/* process */ [](void *self, Steinberg_Vst_ProcessData *data) CALL -> tresult { return ProcI::of(self)->process(data); },
	/* getTailSamples: no tail */ [](void *) CALL -> Steinberg_uint32 { return 0; },
};

static const Steinberg_Vst_IEditControllerVtbl kControllerVtbl = {
	t_query<CtrlI>,
	t_add_ref<CtrlI>,
	t_release<CtrlI>,
	/* initialize */ [](void *self, Steinberg_FUnknown *ctx) CALL -> tresult { return CtrlI::of(self)->initialize(ctx); },
	/* terminate */ [](void *self) CALL -> tresult { return CtrlI::of(self)->terminate(); },
	/* setComponentState: same object, the parameters are already loaded */
	[](void *, Steinberg_IBStream *) CALL -> tresult { return Steinberg_kResultOk; },
	/* setState (controller-only state: none) */ [](void *, Steinberg_IBStream *) CALL -> tresult { return Steinberg_kResultOk; },
	/* getState */ [](void *, Steinberg_IBStream *) CALL -> tresult { return Steinberg_kResultOk; },
	/* getParameterCount */ [](void *) CALL -> Steinberg_int32 { return kNumParams; },
	/* getParameterInfo */
	[](void *self, Steinberg_int32 index, Steinberg_Vst_ParameterInfo *info) CALL -> tresult {
		return CtrlI::of(self)->param_info(index, info);
	},
	/* getParamStringByValue */
	[](void *self, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v, Steinberg_Vst_String128 s) CALL -> tresult {
		return CtrlI::of(self)->param_string(id, v, s);
	},
	/* getParamValueByString */
	[](void *self, Steinberg_Vst_ParamID id, Steinberg_Vst_TChar *s, Steinberg_Vst_ParamValue *v) CALL -> tresult {
		return CtrlI::of(self)->param_from_string(id, s, v);
	},
	/* normalizedParamToPlain */
	[](void *, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) CALL -> Steinberg_Vst_ParamValue {
		return id < (u32)kNumParams ? param_to_plain((int)id, v) : v;
	},
	/* plainParamToNormalized */
	[](void *, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) CALL -> Steinberg_Vst_ParamValue {
		return id < (u32)kNumParams ? (double)plain_to_param((int)id, v) : v;
	},
	/* getParamNormalized */
	[](void *self, Steinberg_Vst_ParamID id) CALL -> Steinberg_Vst_ParamValue {
		return CtrlI::of(self)->get_param((int)id);
	},
	/* setParamNormalized */
	[](void *self, Steinberg_Vst_ParamID id, Steinberg_Vst_ParamValue v) CALL -> tresult {
		if (id >= (u32)kNumParams)
			return Steinberg_kInvalidArgument;
		CtrlI::of(self)->set_param((int)id, v);
		return Steinberg_kResultOk;
	},
	/* setComponentHandler */
	[](void *self, Steinberg_Vst_IComponentHandler *h) CALL -> tresult { return CtrlI::of(self)->set_handler(h); },
	/* createView */
	[](void *self, Steinberg_FIDString name) CALL -> Steinberg_IPlugView * { return CtrlI::of(self)->create_view(name); },
};

/* ---- Effect implementation -------------------------------------------- */

Effect::Effect()
{
	component = {&kComponentVtbl, this};
	processor = {&kProcessorVtbl, this};
	controller = {&kControllerVtbl, this};
	for (int i = 0; i < kNumParams; i++)
		params_[i].store(param_default(i));
	dsp_.set_sample_rate(sample_rate_);
	apply_params_if_dirty();
	dsp_.snap_smoothing();
}

Effect::~Effect()
{
	set_handler(nullptr);
}

tresult Effect::query(const Steinberg_TUID iid, void **obj)
{
	if (!obj)
		return Steinberg_kInvalidArgument;
	if (same_id(iid, Steinberg_FUnknown_iid) || same_id(iid, Steinberg_IPluginBase_iid) ||
	    same_id(iid, Steinberg_Vst_IComponent_iid))
		*obj = &component;
	else if (same_id(iid, Steinberg_Vst_IAudioProcessor_iid))
		*obj = &processor;
	else if (same_id(iid, Steinberg_Vst_IEditController_iid))
		*obj = &controller;
	else {
		*obj = nullptr;
		return Steinberg_kNoInterface;
	}
	add_ref();
	return Steinberg_kResultOk;
}

tresult Effect::terminate()
{
	set_handler(nullptr);
	return Steinberg_kResultOk;
}

tresult Effect::bus_info(int32_t type, int32_t dir, int32_t index, Steinberg_Vst_BusInfo *bus)
{
	if (!bus || type != Steinberg_Vst_MediaTypes_kAudio || index != 0)
		return Steinberg_kInvalidArgument;
	std::memset(bus, 0, sizeof(*bus));
	bus->mediaType = type;
	bus->direction = dir;
	bus->channelCount = channels_;
	copy_utf16(bus->name, dir == Steinberg_Vst_BusDirections_kInput ? "Input" : "Output", 128);
	bus->busType = Steinberg_Vst_BusTypes_kMain;
	bus->flags = Steinberg_Vst_BusInfo_BusFlags_kDefaultActive;
	return Steinberg_kResultOk;
}

tresult Effect::set_active(bool state)
{
	if (state) {
		apply_params_if_dirty();
		dsp_.reset();
	}
	return Steinberg_kResultOk;
}

/* state: "P1LS", u32 version (1), u32 count, float normalized[count] */
static const char kStateMagic[4] = {'P', '1', 'L', 'S'};

static bool read_all(Steinberg_IBStream *s, void *buf, int32_t n)
{
	Steinberg_int32 got = 0;
	return s->lpVtbl->read(s, buf, n, &got) == Steinberg_kResultOk && got == n;
}

static bool write_all(Steinberg_IBStream *s, const void *buf, int32_t n)
{
	Steinberg_int32 put = 0;
	return s->lpVtbl->write(s, const_cast<void *>(buf), n, &put) == Steinberg_kResultOk && put == n;
}

tresult Effect::set_state(Steinberg_IBStream *s)
{
	if (!s)
		return Steinberg_kInvalidArgument;
	char magic[4];
	uint32_t version = 0, count = 0;
	if (!read_all(s, magic, 4) || std::memcmp(magic, kStateMagic, 4) != 0 || !read_all(s, &version, 4) ||
	    version != 1 || !read_all(s, &count, 4) || count > 64)
		return Steinberg_kResultFalse;
	for (uint32_t i = 0; i < count; i++) {
		float v;
		if (!read_all(s, &v, 4))
			return Steinberg_kResultFalse;
		if ((int)i < kNumParams)
			set_param((int)i, v); /* clamps, NaN -> 0 */
	}
	return Steinberg_kResultOk;
}

tresult Effect::get_state(Steinberg_IBStream *s)
{
	if (!s)
		return Steinberg_kInvalidArgument;
	const uint32_t version = 1, count = kNumParams;
	if (!write_all(s, kStateMagic, 4) || !write_all(s, &version, 4) || !write_all(s, &count, 4))
		return Steinberg_kResultFalse;
	for (int i = 0; i < kNumParams; i++) {
		const float v = get_param(i);
		if (!write_all(s, &v, 4))
			return Steinberg_kResultFalse;
	}
	return Steinberg_kResultOk;
}

static int channels_of(Steinberg_Vst_SpeakerArrangement arr)
{
	if (arr == Steinberg_Vst_SpeakerArr_kStereo)
		return 2;
	if (arr == Steinberg_Vst_SpeakerArr_kMono)
		return 1;
	return 0;
}

tresult Effect::set_arrangements(Steinberg_Vst_SpeakerArrangement *in, int32_t nin,
				 Steinberg_Vst_SpeakerArrangement *out, int32_t nout)
{
	if (nin != 1 || nout != 1 || !in || !out)
		return Steinberg_kResultFalse;
	const int ci = channels_of(in[0]), co = channels_of(out[0]);
	if (ci == 0 || ci != co)
		return Steinberg_kResultFalse;
	channels_ = ci;
	return Steinberg_kResultOk;
}

tresult Effect::get_arrangement(int32_t, int32_t index, Steinberg_Vst_SpeakerArrangement *arr)
{
	if (index != 0 || !arr)
		return Steinberg_kInvalidArgument;
	*arr = channels_ == 1 ? Steinberg_Vst_SpeakerArr_kMono : Steinberg_Vst_SpeakerArr_kStereo;
	return Steinberg_kResultOk;
}

tresult Effect::setup_processing(Steinberg_Vst_ProcessSetup *setup)
{
	if (!setup)
		return Steinberg_kInvalidArgument;
	if (setup->symbolicSampleSize != Steinberg_Vst_SymbolicSampleSizes_kSample32)
		return Steinberg_kResultFalse;
	if (setup->sampleRate >= kMinSampleRate && setup->sampleRate <= kMaxSampleRate) {
		sample_rate_ = setup->sampleRate;
		dsp_.set_sample_rate(sample_rate_);
		dirty_.store(true);
		apply_params_if_dirty();
		dsp_.snap_smoothing();
	}
	return Steinberg_kResultOk;
}

tresult Effect::process(Steinberg_Vst_ProcessData *data)
{
	if (!data)
		return Steinberg_kInvalidArgument;

	/* parameter changes from the host (automation, GUI edits): the last
	 * value of each queue is applied for this block */
	if (Steinberg_Vst_IParameterChanges *pc = data->inputParameterChanges) {
		const int32_t n = pc->lpVtbl->getParameterCount(pc);
		for (int32_t i = 0; i < n; i++) {
			Steinberg_Vst_IParamValueQueue *q = pc->lpVtbl->getParameterData(pc, i);
			if (!q)
				continue;
			const int32_t points = q->lpVtbl->getPointCount(q);
			Steinberg_int32 offset = 0;
			Steinberg_Vst_ParamValue v = 0.0;
			if (points > 0 && q->lpVtbl->getPoint(q, points - 1, &offset, &v) == Steinberg_kResultOk)
				set_param((int)q->lpVtbl->getParameterId(q), v);
		}
	}
	apply_params_if_dirty();

	if (data->numSamples <= 0 || data->numOutputs < 1 || !data->outputs)
		return Steinberg_kResultOk; /* parameter flush only */
	if (data->symbolicSampleSize != Steinberg_Vst_SymbolicSampleSizes_kSample32)
		return Steinberg_kResultFalse;

	Steinberg_Vst_AudioBusBuffers &ob = data->outputs[0];
	float **out = ob.Steinberg_Vst_AudioBusBuffers_channelBuffers32;
	if (!out)
		return Steinberg_kResultOk;
	const float *in[kMaxChannels] = {nullptr, nullptr};
	int in_ch = 0;
	if (data->numInputs > 0 && data->inputs && data->inputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32) {
		in_ch = data->inputs[0].numChannels;
		for (int c = 0; c < in_ch && c < kMaxChannels; c++)
			in[c] = data->inputs[0].Steinberg_Vst_AudioBusBuffers_channelBuffers32[c];
	}
	int ch = ob.numChannels < kMaxChannels ? ob.numChannels : kMaxChannels;
	if (in_ch == 1 && ch == 2)
		in[1] = in[0];

	float *dst[kMaxChannels] = {nullptr, nullptr};
	for (int c = 0; c < ch; c++)
		dst[c] = out[c];
	if (ch > 0)
		dsp_.process(in, dst, ch, data->numSamples);
	for (int c = ch; c < ob.numChannels; c++)
		if (out[c])
			std::memset(out[c], 0, sizeof(float) * (size_t)data->numSamples);
	ob.silenceFlags = 0;
	return Steinberg_kResultOk;
}

tresult Effect::param_info(int32_t index, Steinberg_Vst_ParameterInfo *info)
{
	if (!info || index < 0 || index >= kNumParams)
		return Steinberg_kInvalidArgument;
	std::memset(info, 0, sizeof(*info));
	info->id = (u32)index;
	copy_utf16(info->title, param_label(index), 128);
	copy_utf16(info->shortTitle, param_name(index), 128);
	copy_utf16(info->units, param_unit(index), 128);
	info->stepCount = index == kParamAutoRelease ? 1 : 0;
	info->defaultNormalizedValue = param_default(index);
	info->unitId = 0; /* root unit */
	info->flags = Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate;
	if (index == kParamAutoRelease)
		info->flags |= Steinberg_Vst_ParameterInfo_ParameterFlags_kIsList;
	return Steinberg_kResultOk;
}

tresult Effect::param_string(u32 id, double norm, Steinberg_Vst_TChar *out)
{
	if (!out || id >= (u32)kNumParams)
		return Steinberg_kInvalidArgument;
	char buf[64];
	param_display((int)id, clamp01(norm), buf, sizeof(buf));
	copy_utf16(out, buf, 128);
	return Steinberg_kResultOk;
}

tresult Effect::param_from_string(u32 id, const Steinberg_Vst_TChar *in, double *norm)
{
	if (!in || !norm || id >= (u32)kNumParams)
		return Steinberg_kInvalidArgument;
	char buf[64];
	utf16_to_ascii(in, buf, sizeof(buf));
	if (id == (u32)kParamAutoRelease) {
		const char c = buf[0] | 0x20;
		if (!std::strncmp(buf, "On", 2) || !std::strncmp(buf, "on", 2) || buf[0] == '1')
			*norm = 1.0;
		else if (c == 'o' || buf[0] == '0')
			*norm = 0.0;
		else
			return Steinberg_kResultFalse;
		return Steinberg_kResultOk;
	}
	char *end = nullptr;
	const double v = std::strtod(buf, &end);
	if (end == buf || !(v == v))
		return Steinberg_kResultFalse;
	*norm = plain_to_param((int)id, v);
	return Steinberg_kResultOk;
}

tresult Effect::set_handler(Steinberg_Vst_IComponentHandler *h)
{
	std::lock_guard<std::mutex> lock(handler_mutex_);
	if (h == handler_)
		return Steinberg_kResultOk;
	if (h)
		h->lpVtbl->addRef(h);
	if (handler_)
		handler_->lpVtbl->release(handler_);
	handler_ = h;
	return Steinberg_kResultOk;
}

void Effect::send(const HostCall &c)
{
	std::lock_guard<std::mutex> lock(handler_mutex_);
	Steinberg_Vst_IComponentHandler *h = handler_;
	if (!h)
		return;
	switch (c.kind) {
	case kBegin:
		h->lpVtbl->beginEdit(h, (u32)c.id);
		break;
	case kPerform:
		h->lpVtbl->performEdit(h, (u32)c.id, c.value);
		break;
	case kEnd:
		h->lpVtbl->endEdit(h, (u32)c.id);
		break;
	}
}

void Effect::host_call(CallKind kind, int32_t id, double value)
{
	const HostCall c = {kind, id, value};
	if (queue_host_calls_) {
		std::lock_guard<std::mutex> lock(host_calls_mutex_);
		if (host_calls_.size() < 4096)
			host_calls_.push_back(c);
		return;
	}
	send(c);
}

void Effect::flush_host_calls()
{
	std::vector<HostCall> calls;
	{
		std::lock_guard<std::mutex> lock(host_calls_mutex_);
		calls.swap(host_calls_);
	}
	for (const HostCall &c : calls)
		send(c);
}

/* ======================================================================
 *  IPlugView
 * ==================================================================== */

#if P1_HAS_EDITOR

class PlugView {
public:
	explicit PlugView(Effect *fx) : fx_(fx), editor_(fx)
	{
		view = {&kViewVtbl, this};
#if defined(P1_WITH_X11)
		timer = {&kTimerVtbl, this};
#endif
		fx_->add_ref();
	}
	~PlugView()
	{
		removed();
		fx_->release();
	}

	u32 add_ref() { return ++refs_; }
	u32 release()
	{
		const u32 r = --refs_;
		if (r == 0)
			delete this;
		return r;
	}
	tresult query(const Steinberg_TUID iid, void **obj)
	{
		if (!obj)
			return Steinberg_kInvalidArgument;
		if (same_id(iid, Steinberg_FUnknown_iid) || same_id(iid, Steinberg_IPlugView_iid))
			*obj = &view;
#if defined(P1_WITH_X11)
		else if (same_id(iid, Steinberg_Linux_ITimerHandler_iid))
			*obj = &timer;
#endif
		else {
			*obj = nullptr;
			return Steinberg_kNoInterface;
		}
		add_ref();
		return Steinberg_kResultOk;
	}

	static bool supported(const char *type)
	{
		if (!type)
			return false;
#if defined(_WIN32)
		return !std::strcmp(type, Steinberg_kPlatformTypeHWND);
#elif defined(__APPLE__)
		return !std::strcmp(type, Steinberg_kPlatformTypeNSView);
#else
		return !std::strcmp(type, Steinberg_kPlatformTypeX11EmbedWindowID);
#endif
	}

	tresult attached(void *parent, const char *type)
	{
		if (!parent || !supported(type))
			return Steinberg_kResultFalse;
		if (open_)
			return Steinberg_kResultOk;
		if (!editor_.open(parent))
			return Steinberg_kResultFalse;
		open_ = true;
#if defined(P1_WITH_X11)
		/* our X11 editor runs on its own thread; host notifications are
		 * sent from the host's run loop. Without a run loop, call the
		 * host directly. */
		if (frame_ && frame_->lpVtbl->queryInterface(frame_, Steinberg_Linux_IRunLoop_iid,
							     (void **)&run_loop_) == Steinberg_kResultOk &&
		    run_loop_) {
			if (run_loop_->lpVtbl->registerTimer(run_loop_, (Steinberg_Linux_ITimerHandler *)&timer, 16) !=
			    Steinberg_kResultOk) {
				run_loop_->lpVtbl->release(run_loop_);
				run_loop_ = nullptr;
			}
		}
		if (!run_loop_) {
			fx_->flush_host_calls();
			fx_->set_queue_host_calls(false);
		}
#endif
		return Steinberg_kResultOk;
	}

	tresult removed()
	{
#if defined(P1_WITH_X11)
		if (run_loop_) {
			run_loop_->lpVtbl->unregisterTimer(run_loop_, (Steinberg_Linux_ITimerHandler *)&timer);
			run_loop_->lpVtbl->release(run_loop_);
			run_loop_ = nullptr;
		}
#endif
		if (open_) {
			editor_.close(); /* also flushes queued host calls */
			open_ = false;
		}
		return Steinberg_kResultOk;
	}

	tresult get_size(Steinberg_ViewRect *r)
	{
		if (!r)
			return Steinberg_kInvalidArgument;
		r->left = 0;
		r->top = 0;
		r->right = editor_.rect()->right;
		r->bottom = editor_.rect()->bottom;
		return Steinberg_kResultOk;
	}

	void on_timer() { fx_->flush_host_calls(); }

	Iface<Steinberg_IPlugViewVtbl, PlugView> view;
#if defined(P1_WITH_X11)
	Iface<Steinberg_Linux_ITimerHandlerVtbl, PlugView> timer;
	static const Steinberg_Linux_ITimerHandlerVtbl kTimerVtbl;
#endif
	static const Steinberg_IPlugViewVtbl kViewVtbl;
	Steinberg_IPlugFrame *frame_ = nullptr;

private:
	std::atomic<u32> refs_{1};
	Effect *fx_;
	Editor editor_;
	bool open_ = false;
#if defined(P1_WITH_X11)
	Steinberg_Linux_IRunLoop *run_loop_ = nullptr;
#endif
};

typedef Iface<Steinberg_IPlugViewVtbl, PlugView> ViewI;

const Steinberg_IPlugViewVtbl PlugView::kViewVtbl = {
	t_query<ViewI>,
	t_add_ref<ViewI>,
	t_release<ViewI>,
	/* isPlatformTypeSupported */
	[](void *, Steinberg_FIDString type) CALL -> tresult {
		return PlugView::supported(type) ? Steinberg_kResultTrue : Steinberg_kResultFalse;
	},
	/* attached */
	[](void *self, void *parent, Steinberg_FIDString type) CALL -> tresult { return ViewI::of(self)->attached(parent, type); },
	/* removed */ [](void *self) CALL -> tresult { return ViewI::of(self)->removed(); },
	/* onWheel */ [](void *, float) CALL -> tresult { return Steinberg_kResultFalse; },
	/* onKeyDown */
	[](void *, Steinberg_char16, Steinberg_int16, Steinberg_int16) CALL -> tresult { return Steinberg_kResultFalse; },
	/* onKeyUp */
	[](void *, Steinberg_char16, Steinberg_int16, Steinberg_int16) CALL -> tresult { return Steinberg_kResultFalse; },
	/* getSize */ [](void *self, Steinberg_ViewRect *r) CALL -> tresult { return ViewI::of(self)->get_size(r); },
	/* onSize: fixed size */ [](void *, Steinberg_ViewRect *) CALL -> tresult { return Steinberg_kResultOk; },
	/* onFocus */ [](void *, Steinberg_TBool) CALL -> tresult { return Steinberg_kResultOk; },
	/* setFrame (not reference counted, as in the SDK) */
	[](void *self, Steinberg_IPlugFrame *frame) CALL -> tresult {
		ViewI::of(self)->frame_ = frame;
		return Steinberg_kResultOk;
	},
	/* canResize */ [](void *) CALL -> tresult { return Steinberg_kResultFalse; },
	/* checkSizeConstraint */
	[](void *self, Steinberg_ViewRect *r) CALL -> tresult {
		if (!r)
			return Steinberg_kInvalidArgument;
		Steinberg_ViewRect fixed;
		ViewI::of(self)->get_size(&fixed);
		r->right = r->left + fixed.right;
		r->bottom = r->top + fixed.bottom;
		return Steinberg_kResultOk;
	},
};

#if defined(P1_WITH_X11)
typedef Iface<Steinberg_Linux_ITimerHandlerVtbl, PlugView> TimerI;
const Steinberg_Linux_ITimerHandlerVtbl PlugView::kTimerVtbl = {
	t_query<TimerI>,
	t_add_ref<TimerI>,
	t_release<TimerI>,
	[](void *self) CALL { TimerI::of(self)->on_timer(); },
};
#endif

Steinberg_IPlugView *Effect::create_view(const char *name)
{
	if (!name || std::strcmp(name, "editor") != 0)
		return nullptr;
	PlugView *v = new (std::nothrow) PlugView(this);
	return v ? (Steinberg_IPlugView *)&v->view : nullptr;
}

#else

Steinberg_IPlugView *Effect::create_view(const char *)
{
	return nullptr;
}

#endif /* P1_HAS_EDITOR */

/* ======================================================================
 *  Factory
 * ==================================================================== */

static void fill_class_info(Steinberg_PClassInfo *ci)
{
	std::memset(ci, 0, sizeof(*ci));
	std::memcpy(ci->cid, kClassId, sizeof(Steinberg_TUID));
	ci->cardinality = Steinberg_PClassInfo_ClassCardinality_kManyInstances;
	copy_ascii(ci->category, "Audio Module Class", sizeof(ci->category));
	copy_ascii(ci->name, P1_NAME, sizeof(ci->name));
}

static tresult CALL f_query(void *self, const Steinberg_TUID iid, void **obj)
{
	if (!obj)
		return Steinberg_kInvalidArgument;
	if (same_id(iid, Steinberg_FUnknown_iid) || same_id(iid, Steinberg_IPluginFactory_iid) ||
	    same_id(iid, Steinberg_IPluginFactory2_iid)) {
		*obj = self;
		return Steinberg_kResultOk;
	}
	*obj = nullptr;
	return Steinberg_kNoInterface;
}

/* the factory is a static object: reference counting is a no-op */
static u32 CALL f_add_ref(void *)
{
	return 1;
}
static u32 CALL f_release(void *)
{
	return 1;
}

static tresult CALL f_factory_info(void *, Steinberg_PFactoryInfo *info)
{
	if (!info)
		return Steinberg_kInvalidArgument;
	std::memset(info, 0, sizeof(*info));
	copy_ascii(info->vendor, P1_VENDOR, sizeof(info->vendor));
	info->flags = Steinberg_PFactoryInfo_FactoryFlags_kUnicode;
	return Steinberg_kResultOk;
}

static Steinberg_int32 CALL f_count(void *)
{
	return 1;
}

static tresult CALL f_class_info(void *, Steinberg_int32 index, Steinberg_PClassInfo *info)
{
	if (index != 0 || !info)
		return Steinberg_kInvalidArgument;
	fill_class_info(info);
	return Steinberg_kResultOk;
}

static tresult CALL f_create(void *, Steinberg_FIDString cid, Steinberg_FIDString iid, void **obj)
{
	if (!obj)
		return Steinberg_kInvalidArgument;
	*obj = nullptr;
	if (!same_id(cid, kClassId))
		return Steinberg_kNoInterface;
	Effect *fx = new (std::nothrow) Effect();
	if (!fx)
		return Steinberg_kOutOfMemory;
	const tresult r = fx->query(iid, obj);
	fx->release(); /* the query holds the only reference now (or none) */
	return r;
}

static tresult CALL f_class_info2(void *, Steinberg_int32 index, Steinberg_PClassInfo2 *info)
{
	if (index != 0 || !info)
		return Steinberg_kInvalidArgument;
	std::memset(info, 0, sizeof(*info));
	Steinberg_PClassInfo base;
	fill_class_info(&base);
	std::memcpy(info->cid, base.cid, sizeof(Steinberg_TUID));
	info->cardinality = base.cardinality;
	std::memcpy(info->category, base.category, sizeof(info->category));
	std::memcpy(info->name, base.name, sizeof(info->name));
	info->classFlags = 0; /* processor and controller are one object */
	copy_ascii(info->subCategories, "Fx|Dynamics|Mastering", sizeof(info->subCategories));
	copy_ascii(info->vendor, P1_VENDOR, sizeof(info->vendor));
	copy_ascii(info->version, P1_VERSION_STR, sizeof(info->version));
	copy_ascii(info->sdkVersion, "VST 3.7.12", sizeof(info->sdkVersion));
	return Steinberg_kResultOk;
}

static Steinberg_IPluginFactory2Vtbl kFactoryVtbl = {
	f_query, f_add_ref, f_release, f_factory_info, f_count, f_class_info, f_create, f_class_info2,
};

static Steinberg_IPluginFactory2 g_factory = {&kFactoryVtbl};

} // namespace vst3
} // namespace p1

P1_EXPORT Steinberg_IPluginFactory *GetPluginFactory()
{
	return (Steinberg_IPluginFactory *)&p1::vst3::g_factory;
}

#if defined(_WIN32)
P1_EXPORT bool InitDll()
{
	return true;
}
P1_EXPORT bool ExitDll()
{
	return true;
}
#elif defined(__APPLE__)
/* the host passes a CFBundleRef */
P1_EXPORT bool bundleEntry(void *)
{
	return true;
}
P1_EXPORT bool bundleExit()
{
	return true;
}
#else
P1_EXPORT bool ModuleEntry(void *)
{
	return true;
}
P1_EXPORT bool ModuleExit()
{
	return true;
}
#endif
