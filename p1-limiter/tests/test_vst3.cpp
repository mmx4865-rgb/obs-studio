/*
 * P1 LIMITER - minimal VST3 host test
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Loads the VST3 module the way a host does (GetPluginFactory), creates the
 * effect and checks: class info, buses, parameters, sample-accurate zero
 * latency, brickwall ceiling, parameter changes through process(),
 * state save / restore and the editor view.
 *
 *   test_vst3 <path to P1Limiter.so / .vst3 module>
 */

#include "../src/vst3/vst3_c_api.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static const double kPi = 3.14159265358979323846;
static int g_fail = 0;
#define CHECK(c, ...)                                   \
	do {                                            \
		if (!(c)) {                             \
			std::printf("FAIL: " __VA_ARGS__); \
			std::printf("\n");              \
			g_fail++;                       \
		}                                       \
	} while (0)

#define CALL SMTG_STDMETHODCALLTYPE /* named functions only */
typedef Steinberg_tresult tresult;

/* ---- memory IBStream ---- */
struct MemStream {
	Steinberg_IBStream iface;
	std::vector<char> data;
	size_t pos = 0;
};
static MemStream *ms(void *s)
{
	return reinterpret_cast<MemStream *>(s);
}
static tresult CALL ms_query(void *, const Steinberg_TUID, void **o)
{
	*o = nullptr;
	return Steinberg_kNoInterface;
}
static Steinberg_uint32 CALL ms_ref(void *)
{
	return 1;
}
static tresult CALL ms_read(void *s, void *buf, Steinberg_int32 n, Steinberg_int32 *got)
{
	MemStream *m = ms(s);
	size_t k = (size_t)n;
	if (m->pos + k > m->data.size())
		k = m->data.size() - m->pos;
	std::memcpy(buf, m->data.data() + m->pos, k);
	m->pos += k;
	if (got)
		*got = (Steinberg_int32)k;
	return Steinberg_kResultOk;
}
static tresult CALL ms_write(void *s, void *buf, Steinberg_int32 n, Steinberg_int32 *put)
{
	MemStream *m = ms(s);
	m->data.insert(m->data.end(), (char *)buf, (char *)buf + n);
	if (put)
		*put = n;
	return Steinberg_kResultOk;
}
static tresult CALL ms_seek(void *s, Steinberg_int64 p, Steinberg_int32, Steinberg_int64 *r)
{
	ms(s)->pos = (size_t)p;
	if (r)
		*r = p;
	return Steinberg_kResultOk;
}
static tresult CALL ms_tell(void *s, Steinberg_int64 *p)
{
	*p = (Steinberg_int64)ms(s)->pos;
	return Steinberg_kResultOk;
}
static Steinberg_IBStreamVtbl g_ms_vtbl = {ms_query, ms_ref, ms_ref, ms_read, ms_write, ms_seek, ms_tell};

/* ---- one-point parameter change list ---- */
struct Queue {
	Steinberg_Vst_IParamValueQueue iface;
	Steinberg_Vst_ParamID id;
	double value;
};
struct Changes {
	Steinberg_Vst_IParameterChanges iface;
	std::vector<Queue> queues;
};
static Steinberg_Vst_ParamID CALL q_id(void *q)
{
	return reinterpret_cast<Queue *>(q)->id;
}
static Steinberg_int32 CALL q_count(void *)
{
	return 1;
}
static tresult CALL q_get(void *q, Steinberg_int32 i, Steinberg_int32 *off, Steinberg_Vst_ParamValue *v)
{
	if (i != 0)
		return Steinberg_kInvalidArgument;
	*off = 0;
	*v = reinterpret_cast<Queue *>(q)->value;
	return Steinberg_kResultOk;
}
static tresult CALL q_add(void *, Steinberg_int32, Steinberg_Vst_ParamValue, Steinberg_int32 *)
{
	return Steinberg_kResultFalse;
}
static Steinberg_Vst_IParamValueQueueVtbl g_q_vtbl = {ms_query, ms_ref, ms_ref, q_id, q_count, q_get, q_add};
static Steinberg_int32 CALL c_count(void *c)
{
	return (Steinberg_int32)reinterpret_cast<Changes *>(c)->queues.size();
}
static Steinberg_Vst_IParamValueQueue *CALL c_get(void *c, Steinberg_int32 i)
{
	return &reinterpret_cast<Changes *>(c)->queues[(size_t)i].iface;
}
static Steinberg_Vst_IParamValueQueue *CALL c_add(void *, const Steinberg_Vst_ParamID *, Steinberg_int32 *)
{
	return nullptr;
}
static Steinberg_Vst_IParameterChangesVtbl g_c_vtbl = {ms_query, ms_ref, ms_ref, c_count, c_get, c_add};

/* ---- helpers ---- */
static std::string ascii(const Steinberg_char16 *s)
{
	std::string r;
	for (; *s; s++)
		r += (char)*s;
	return r;
}

struct Fx {
	Steinberg_Vst_IComponent *comp = nullptr;
	Steinberg_Vst_IAudioProcessor *proc = nullptr;
	Steinberg_Vst_IEditController *ctrl = nullptr;
};

static void run(Fx &fx, std::vector<float> &l, std::vector<float> &r, Changes *changes = nullptr)
{
	float *in[2] = {l.data(), r.data()};
	std::vector<float> ol(l.size()), orr(r.size());
	float *out[2] = {ol.data(), orr.data()};
	Steinberg_Vst_AudioBusBuffers ib = {}, ob = {};
	ib.numChannels = 2;
	ib.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = in;
	ob.numChannels = 2;
	ob.Steinberg_Vst_AudioBusBuffers_channelBuffers32 = out;
	Steinberg_Vst_ProcessData d = {};
	d.processMode = Steinberg_Vst_ProcessModes_kRealtime;
	d.symbolicSampleSize = Steinberg_Vst_SymbolicSampleSizes_kSample32;
	d.numSamples = (Steinberg_int32)l.size();
	d.numInputs = 1;
	d.numOutputs = 1;
	d.inputs = &ib;
	d.outputs = &ob;
	d.inputParameterChanges = changes ? &changes->iface : nullptr;
	CHECK(fx.proc->lpVtbl->process(fx.proc, &d) == Steinberg_kResultOk, "process");
	l.swap(ol);
	r.swap(orr);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		std::printf("usage: test_vst3 <module>\n");
		return 2;
	}
#if defined(_WIN32)
	HMODULE lib = LoadLibraryA(argv[1]);
	auto get = lib ? (Steinberg_IPluginFactory * (*)())(void *) GetProcAddress(lib, "GetPluginFactory") : nullptr;
#else
	void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!lib)
		std::printf("dlopen: %s\n", dlerror());
#if defined(__APPLE__)
	const char *entry_name = "bundleEntry", *exit_name = "bundleExit";
#else
	const char *entry_name = "ModuleEntry", *exit_name = "ModuleExit";
#endif
	auto entry = lib ? (bool (*)(void *))dlsym(lib, entry_name) : nullptr;
	CHECK(entry && entry(lib), "%s", entry_name);
	auto get = lib ? (Steinberg_IPluginFactory * (*)()) dlsym(lib, "GetPluginFactory") : nullptr;
#endif
	if (!get) {
		std::printf("FAIL: GetPluginFactory not found\n");
		return 1;
	}
	Steinberg_IPluginFactory *f = get();

	Steinberg_PFactoryInfo fi;
	CHECK(f->lpVtbl->getFactoryInfo(f, &fi) == Steinberg_kResultOk && !std::strcmp(fi.vendor, "PULSE"), "factory info");
	CHECK(f->lpVtbl->countClasses(f) == 1, "one class");
	Steinberg_PClassInfo ci;
	CHECK(f->lpVtbl->getClassInfo(f, 0, &ci) == Steinberg_kResultOk, "class info");
	CHECK(!std::strcmp(ci.category, "Audio Module Class") && !std::strcmp(ci.name, "P1 LIMITER"), "class name/category");
	Steinberg_IPluginFactory2 *f2 = nullptr;
	CHECK(f->lpVtbl->queryInterface(f, Steinberg_IPluginFactory2_iid, (void **)&f2) == Steinberg_kResultOk, "factory2");
	if (f2) {
		Steinberg_PClassInfo2 c2;
		CHECK(f2->lpVtbl->getClassInfo2(f2, 0, &c2) == Steinberg_kResultOk &&
			      std::strstr(c2.subCategories, "Fx") != nullptr,
		      "class info 2");
		std::printf("class: %s / %s / %s %s\n", c2.name, c2.subCategories, c2.vendor, c2.version);
	}

	Fx fx;
	CHECK(f->lpVtbl->createInstance(f, ci.cid, Steinberg_Vst_IComponent_iid, (void **)&fx.comp) == Steinberg_kResultOk &&
		      fx.comp,
	      "createInstance");
	if (!fx.comp)
		return 1;
	CHECK(fx.comp->lpVtbl->initialize(fx.comp, nullptr) == Steinberg_kResultOk, "initialize");
	CHECK(fx.comp->lpVtbl->queryInterface(fx.comp, Steinberg_Vst_IAudioProcessor_iid, (void **)&fx.proc) ==
		      Steinberg_kResultOk,
	      "IAudioProcessor");
	CHECK(fx.comp->lpVtbl->queryInterface(fx.comp, Steinberg_Vst_IEditController_iid, (void **)&fx.ctrl) ==
		      Steinberg_kResultOk,
	      "IEditController (single component)");
	if (!fx.proc || !fx.ctrl)
		return 1;

	/* buses */
	CHECK(fx.comp->lpVtbl->getBusCount(fx.comp, Steinberg_Vst_MediaTypes_kAudio, Steinberg_Vst_BusDirections_kInput) == 1,
	      "1 audio input bus");
	CHECK(fx.comp->lpVtbl->getBusCount(fx.comp, Steinberg_Vst_MediaTypes_kEvent, Steinberg_Vst_BusDirections_kInput) == 0,
	      "no event bus");
	Steinberg_Vst_SpeakerArrangement st = Steinberg_Vst_SpeakerArr_kStereo, mono = Steinberg_Vst_SpeakerArr_kMono,
					 five = Steinberg_Vst_SpeakerArr_k50;
	CHECK(fx.proc->lpVtbl->setBusArrangements(fx.proc, &five, 1, &five, 1) != Steinberg_kResultOk, "5.0 refused");
	CHECK(fx.proc->lpVtbl->setBusArrangements(fx.proc, &mono, 1, &mono, 1) == Steinberg_kResultOk, "mono accepted");
	CHECK(fx.proc->lpVtbl->setBusArrangements(fx.proc, &st, 1, &st, 1) == Steinberg_kResultOk, "stereo accepted");
	CHECK(fx.proc->lpVtbl->canProcessSampleSize(fx.proc, Steinberg_Vst_SymbolicSampleSizes_kSample32) ==
		      Steinberg_kResultOk,
	      "32 bit");
	CHECK(fx.proc->lpVtbl->getLatencySamples(fx.proc) == 0, "zero latency reported");

	/* parameters */
	CHECK(fx.ctrl->lpVtbl->getParameterCount(fx.ctrl) == 4, "4 parameters");
	const char *titles[4] = {"THRESHOLD", "CEILING", "RELEASE", "AUTO RELEASE"};
	for (int i = 0; i < 4; i++) {
		Steinberg_Vst_ParameterInfo pi;
		CHECK(fx.ctrl->lpVtbl->getParameterInfo(fx.ctrl, i, &pi) == Steinberg_kResultOk, "param info %d", i);
		CHECK(ascii(pi.title) == titles[i], "param %d title %s", i, ascii(pi.title).c_str());
		CHECK(pi.flags & Steinberg_Vst_ParameterInfo_ParameterFlags_kCanAutomate, "param %d automatable", i);
	}
	Steinberg_Vst_String128 s;
	fx.ctrl->lpVtbl->getParamStringByValue(fx.ctrl, 0, 0.75, s);
	CHECK(ascii(s) == "-6.0", "threshold 0.75 -> %s", ascii(s).c_str());
	CHECK(std::fabs(fx.ctrl->lpVtbl->normalizedParamToPlain(fx.ctrl, 1, 0.0) + 12.0) < 1e-9, "ceiling plain");
	Steinberg_char16 txt[8] = {'-', '3', '.', '0', 0};
	double v = -1;
	CHECK(fx.ctrl->lpVtbl->getParamValueByString(fx.ctrl, 1, txt, &v) == Steinberg_kResultOk && std::fabs(v - 0.75) < 1e-6,
	      "ceiling from string");

	/* processing: 997 Hz sine at 0 dBFS, default -6 / -1 dB */
	Steinberg_Vst_ProcessSetup setup = {Steinberg_Vst_ProcessModes_kRealtime,
					    Steinberg_Vst_SymbolicSampleSizes_kSample32, 4800, 48000.0};
	CHECK(fx.proc->lpVtbl->setupProcessing(fx.proc, &setup) == Steinberg_kResultOk, "setupProcessing");
	CHECK(fx.comp->lpVtbl->setActive(fx.comp, 1) == Steinberg_kResultOk, "setActive");
	fx.proc->lpVtbl->setProcessing(fx.proc, 1);

	const size_t N = 4800;
	double peak = 0.0;
	for (int block = 0; block < 10; block++) {
		std::vector<float> l(N), r(N);
		for (size_t i = 0; i < N; i++)
			l[i] = r[i] = (float)std::sin(2 * kPi * 997.0 * (double)(block * N + i) / 48000.0);
		run(fx, l, r);
		for (size_t i = 0; i < N; i++)
			peak = std::fmax(peak, std::fabs(l[i]));
	}
	CHECK(20 * std::log10(peak) <= -1.0 + 1e-4, "ceiling -1 dB: peak %.4f dB", 20 * std::log10(peak));

	/* zero latency: a quiet impulse comes out on the same sample, +6 dB */
	{
		fx.comp->lpVtbl->setActive(fx.comp, 0);
		fx.comp->lpVtbl->setActive(fx.comp, 1);
		std::vector<float> l(N, 0.0f), r(N, 0.0f);
		l[1234] = r[1234] = 0.01f;
		run(fx, l, r);
		size_t at = 0;
		for (size_t i = 0; i < N; i++)
			if (std::fabs(l[i]) > std::fabs(l[at]))
				at = i;
		CHECK(at == 1234, "impulse at %zu (latency %d)", at, (int)at - 1234);
		CHECK(std::fabs(20 * std::log10(l[at] / 0.01) - 6.0) < 0.01, "makeup +6 dB: %.3f",
		      20 * std::log10(l[at] / 0.01));
	}

	/* parameter change through process(): ceiling -> -3 dB (0.75) */
	{
		Changes ch;
		ch.iface.lpVtbl = &g_c_vtbl;
		Queue q;
		q.iface.lpVtbl = &g_q_vtbl;
		q.id = 1;
		q.value = 0.75;
		ch.queues.push_back(q);
		peak = 0.0;
		for (int block = 0; block < 10; block++) {
			std::vector<float> l(N), r(N);
			for (size_t i = 0; i < N; i++)
				l[i] = r[i] = (float)std::sin(2 * kPi * 997.0 * (double)(block * N + i) / 48000.0);
			run(fx, l, r, block == 0 ? &ch : nullptr);
			if (block >= 2)
				for (size_t i = 0; i < N; i++)
					peak = std::fmax(peak, std::fabs(l[i]));
		}
		CHECK(std::fabs(20 * std::log10(peak) + 3.0) < 0.05, "ceiling after change: %.3f dB", 20 * std::log10(peak));
		CHECK(std::fabs(fx.ctrl->lpVtbl->getParamNormalized(fx.ctrl, 1) - 0.75) < 1e-6, "controller sees change");
	}

	/* state round trip */
	{
		MemStream m;
		m.iface.lpVtbl = &g_ms_vtbl;
		CHECK(fx.comp->lpVtbl->getState(fx.comp, &m.iface) == Steinberg_kResultOk, "getState");
		fx.ctrl->lpVtbl->setParamNormalized(fx.ctrl, 1, 0.2);
		m.pos = 0;
		CHECK(fx.comp->lpVtbl->setState(fx.comp, &m.iface) == Steinberg_kResultOk, "setState");
		CHECK(std::fabs(fx.ctrl->lpVtbl->getParamNormalized(fx.ctrl, 1) - 0.75) < 1e-6, "state restored");
		MemStream bad;
		bad.iface.lpVtbl = &g_ms_vtbl;
		bad.data.assign(5, 'x');
		CHECK(fx.comp->lpVtbl->setState(fx.comp, &bad.iface) != Steinberg_kResultOk, "garbage state refused");
		CHECK(std::fabs(fx.ctrl->lpVtbl->getParamNormalized(fx.ctrl, 1) - 0.75) < 1e-6, "garbage left params alone");
	}

	/* NaN input does not poison the output */
	{
		std::vector<float> l(N, NAN), r(N, 0.5f);
		run(fx, l, r);
		bool finite = true;
		for (size_t i = 0; i < N; i++)
			finite &= std::isfinite(l[i]) && std::isfinite(r[i]);
		CHECK(finite, "NaN input -> finite output");
	}

	/* editor view */
	Steinberg_IPlugView *view = fx.ctrl->lpVtbl->createView(fx.ctrl, "editor");
#if defined(_WIN32) || defined(P1_EXPECT_EDITOR)
	CHECK(view != nullptr, "createView");
#endif
	if (view) {
#if defined(_WIN32)
		const char *type = "HWND", *other = "NSView";
#elif defined(__APPLE__)
		const char *type = "NSView", *other = "HWND";
#else
		const char *type = "X11EmbedWindowID", *other = "NSView";
#endif
		CHECK(view->lpVtbl->isPlatformTypeSupported(view, type) == Steinberg_kResultTrue, "platform type");
		CHECK(view->lpVtbl->isPlatformTypeSupported(view, other) != Steinberg_kResultTrue, "no %s", other);
		Steinberg_ViewRect vr;
		CHECK(view->lpVtbl->getSize(view, &vr) == Steinberg_kResultOk && vr.right - vr.left >= 400 &&
			      vr.bottom - vr.top >= 250,
		      "view size %dx%d", vr.right - vr.left, vr.bottom - vr.top);
		std::printf("editor: %dx%d\n", vr.right - vr.left, vr.bottom - vr.top);
		view->lpVtbl->release(view);
	}

	fx.comp->lpVtbl->setActive(fx.comp, 0);
	fx.ctrl->lpVtbl->release(fx.ctrl);
	fx.proc->lpVtbl->release(fx.proc);
	fx.comp->lpVtbl->terminate(fx.comp);
	fx.comp->lpVtbl->release(fx.comp);
	if (f2)
		f2->lpVtbl->release(f2);
	f->lpVtbl->release(f);

#if !defined(_WIN32)
	auto exit_fn = (bool (*)())dlsym(lib, exit_name);
	CHECK(exit_fn && exit_fn(), "%s", exit_name);
	/* no dlclose: hosts keep modules loaded, and LeakSanitizer reports
	 * allocations made by an unloaded module's static init as leaks */
#else
	FreeLibrary(lib);
#endif
	if (g_fail) {
		std::printf("vst3 test: %d FAILED\n", g_fail);
		return 1;
	}
	std::printf("vst3 test: ALL PASSED\n");
	return 0;
}
