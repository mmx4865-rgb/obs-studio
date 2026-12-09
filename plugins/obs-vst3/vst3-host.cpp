/******************************************************************************
    VST 3 host for OBS audio filters.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "vst3-host.hpp"

#include <chrono>
#include <thread>

#include <obs-module.h>
#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>

#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/utility/stringconvert.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

/* ------------------------------------------------------------------------------------------ */
/* Component handler                                                                           */

tresult PLUGIN_API Vst3ComponentHandler::performEdit(ParamID id, ParamValue value)
{
	std::lock_guard<std::mutex> g(mutex);
	/* only the latest value per parameter matters: keeps the list bounded while nothing
	 * processes (filter disabled, source inactive) and the editor is used */
	for (auto &p : pending)
		if (p.first == id) {
			p.second = value;
			return kResultOk;
		}
	pending.emplace_back(id, value);
	return kResultOk;
}

tresult PLUGIN_API Vst3ComponentHandler::restartComponent(int32 flags)
{
	if (flags & kLatencyChanged)
		latencyChanged = true;
	return kResultOk;
}

tresult PLUGIN_API Vst3ComponentHandler::queryInterface(const TUID iid, void **obj)
{
	if (FUnknownPrivate::iidEqual(iid, IComponentHandler::iid) || FUnknownPrivate::iidEqual(iid, FUnknown::iid)) {
		*obj = this;
		return kResultOk;
	}
	*obj = nullptr;
	return kNoInterface;
}

void Vst3ComponentHandler::drain(ParameterChanges &out)
{
	std::unique_lock<std::mutex> g(mutex, std::try_to_lock);
	if (!g.owns_lock() || pending.empty())
		return;
	for (auto &[id, value] : pending) {
		int32 idx = 0;
		if (auto *q = out.addParameterData(id, idx)) {
			int32 pi = 0;
			q->addPoint(0, value, pi);
		}
	}
	pending.clear();
}

/* ------------------------------------------------------------------------------------------ */
/* Plug-in modules stay loaded                                                                 */

/* A plug-in module (DLL) is loaded once and stays loaded until OBS exits. Unloading it again
 * (ExitDll / FreeLibrary) is where plug-ins most often hang or crash - e.g. JUCE plug-ins whose
 * interface was open - and it froze the UI thread (deleting a filter, closing OBS). The map is
 * never freed on purpose: at exit the process ends without running the plug-ins' unload code. */
static std::mutex g_modules_mutex;
static auto *g_modules = new std::map<std::string, VST3::Hosting::Module::Ptr>();

/* one entry per file, however its path is spelled (separators, relative parts) */
static std::string module_key(const std::string &path)
{
	std::error_code ec;
	const auto c = std::filesystem::weakly_canonical(std::filesystem::u8path(path), ec);
	return ec ? path : c.u8string();
}

static VST3::Hosting::Module::Ptr keep_module(const std::string &path, std::string &error)
{
	std::lock_guard<std::mutex> g(g_modules_mutex);
	const std::string key = module_key(path);
	auto it = g_modules->find(key);
	if (it != g_modules->end())
		return it->second;
	auto mod = VST3::Hosting::Module::create(path, error);
	if (mod)
		g_modules->emplace(key, mod);
	return mod;
}

/* ------------------------------------------------------------------------------------------ */
/* Global host context                                                                         */

static HostApplication *g_hostApp = nullptr;

void vst3_host_global_init()
{
	if (!g_hostApp) {
		g_hostApp = new HostApplication();
		PluginContextFactory::instance().setPluginContext(g_hostApp);
	}
}

void vst3_host_global_free()
{
	PluginContextFactory::instance().setPluginContext(nullptr);
	delete g_hostApp;
	g_hostApp = nullptr;
}

/* ------------------------------------------------------------------------------------------ */
/* Host                                                                                        */

Vst3Host::Vst3Host() : inChanges(64) {}

Vst3Host::~Vst3Host()
{
	unload();
}

std::string Vst3Host::pluginName() const
{
	if (provider)
		return provider->getClassInfo().name();
	return {};
}

int Vst3Host::latencySamples() const
{
	return processor ? (int)processor->getLatencySamples() : 0;
}

bool Vst3Host::setupBuses(int obsChannels, int wantOutBus, uint64_t wantExtra)
{
	const int32 nIn = component->getBusCount(kAudio, kInput);
	const int32 nOut = component->getBusCount(kAudio, kOutput);
	if (nOut < 1)
		return false;
	hasInput = nIn > 0;

	outNames.clear();
	for (int32 i = 0; i < nOut; i++) {
		BusInfo bi{};
		component->getBusInfo(kAudio, kOutput, i, bi);
		std::string n = Steinberg::Vst::StringConvert::convert(bi.name);
		outNames.push_back(n.empty() ? "Output " + std::to_string(i + 1) : n);
	}
	outBus = (wantOutBus >= 0 && wantOutBus < nOut) ? wantOutBus : 0;
	extraMask = 0;
	for (int32 i = 0; i < nOut && i < 64; i++)
		if ((wantExtra >> i) & 1 && i != outBus)
			extraMask |= 1ULL << i;

	/* Prefer an arrangement matching OBS (mono or stereo); fall back to whatever the plugin
	 * proposes. Extra OBS channels (e.g. 5.1) beyond the plugin's bus pass through. */
	SpeakerArrangement want = obsChannels == 1 ? SpeakerArr::kMono : SpeakerArr::kStereo;
	std::vector<SpeakerArrangement> ins(std::max(nIn, 0), SpeakerArr::kEmpty);
	std::vector<SpeakerArrangement> outs(nOut, SpeakerArr::kEmpty);
	if (hasInput)
		ins[0] = want;
	auto used = [&](int32 i) { return i == 0 || i == outBus || ((extraMask >> i) & 1); };
	for (int32 i = 0; i < nOut; i++)
		if (used(i))
			outs[i] = want;
	if (processor->setBusArrangements(ins.data(), nIn, outs.data(), nOut) != kResultTrue) {
		SpeakerArrangement alt = want == SpeakerArr::kMono ? SpeakerArr::kStereo : SpeakerArr::kMono;
		if (hasInput)
			ins[0] = alt;
		for (int32 i = 0; i < nOut; i++)
			if (used(i))
				outs[i] = alt;
		if (processor->setBusArrangements(ins.data(), nIn, outs.data(), nOut) != kResultTrue) {
			/* keep whatever the plug-in proposes for the other buses */
			for (int32 i = 0; i < nOut; i++)
				processor->getBusArrangement(kOutput, i, outs[i]);
		}
	}

	SpeakerArrangement arr = 0;
	if (hasInput && processor->getBusArrangement(kInput, 0, arr) == kResultTrue)
		inChannels = SpeakerArr::getChannelCount(arr);
	if (processor->getBusArrangement(kOutput, outBus, arr) == kResultTrue)
		outChannels = SpeakerArr::getChannelCount(arr);
	outChannelsShared = outChannels;
	extraChannels.assign(nOut, 0);
	for (int32 i = 0; i < nOut; i++)
		if ((extraMask >> i) & 1 && processor->getBusArrangement(kOutput, i, arr) == kResultTrue)
			extraChannels[i] = SpeakerArr::getChannelCount(arr);

	/* Main input, main output and the selected output are used; side-chains etc. stay off. */
	if (hasInput)
		component->activateBus(kAudio, kInput, 0, true);
	component->activateBus(kAudio, kOutput, 0, true);
	for (int32 i = 1; i < nOut; i++)
		if (i == outBus || ((extraMask >> i) & 1))
			component->activateBus(kAudio, kOutput, i, true);
	return outChannels > 0;
}

bool Vst3Host::load(const std::string &path, const std::string &classUid, double sampleRate, int obsChannels,
		    std::string &error, int outputBus, uint64_t extraOutputs)
{
	unload();
	std::lock_guard<std::mutex> g(lock);

	module = keep_module(path, error);
	if (!module) {
		if (error.empty())
			error = "Err.LoadModule";
		return false;
	}

	const VST3::Hosting::ClassInfo *fx = nullptr;
	auto infos = module->getFactory().classInfos();
	for (auto &ci : infos) {
		if (ci.category() != kVstAudioEffectClass)
			continue;
		if (classUid.empty() || ci.ID().toString() == classUid) {
			fx = &ci;
			break;
		}
	}
	if (!fx) {
		error = classUid.empty() ? "Err.NoEffect" : "Err.NotFound";
		shutdownLocked();
		return false;
	}

	provider = owned(new PlugProvider(module->getFactory(), *fx, true));
	if (!provider->initialize()) {
		error = "Err.Init";
		shutdownLocked();
		return false;
	}
	component = provider->getComponentPtr();
	editController = provider->getControllerPtr();
	processor = FUnknownPtr<IAudioProcessor>(component);
	if (!component || !processor) {
		error = "Err.NoProcessor";
		shutdownLocked();
		return false;
	}
	if (editController)
		editController->setComponentHandler(&handler);

	rate = sampleRate;
	if (!setupBuses(obsChannels, outputBus, extraOutputs)) {
		error = "Err.BusLayout";
		shutdownLocked();
		return false;
	}
	if (processor->canProcessSampleSize(kSample32) != kResultTrue) {
		error = "Err.NoFloat";
		shutdownLocked();
		return false;
	}

	ProcessSetup setup{kRealtime, kSample32, kMaxBlock, sampleRate};
	if (processor->setupProcessing(setup) != kResultOk) {
		error = "Err.Setup";
		shutdownLocked();
		return false;
	}
	if (component->setActive(true) != kResultOk) {
		error = "Err.Activate";
		shutdownLocked();
		return false;
	}
	data.prepare(*component, kMaxBlock, kSample32);
	data.inputParameterChanges = &inChanges;
	data.processMode = kRealtime;
	data.symbolicSampleSize = kSample32;
	std::memset(&context, 0, sizeof(context));
	context.sampleRate = sampleRate;
	/* what a DAW gives while playing: tempo, time signature, musical position */
	context.state = ProcessContext::kPlaying | ProcessContext::kTempoValid | ProcessContext::kTimeSigValid |
			ProcessContext::kProjectTimeMusicValid | ProcessContext::kBarPositionValid |
			ProcessContext::kContTimeValid | ProcessContext::kSystemTimeValid;
	context.timeSigNumerator = 4;
	context.timeSigDenominator = 4;
	context.tempo = tempoShared.load();
	ppq = (double)context.projectTimeSamples / sampleRate * context.tempo / 60.0;
	data.processContext = &context;
	latencyShared = (int)processor->getLatencySamples();
	handler.latencyChanged = false;
	processor->setProcessing(true);

	loadAvg = 0.0;
	loadMax = 0.0;
	modulePath = path;
	loadedUid = fx->ID().toString();
	isLoaded = true;
	blog(LOG_INFO, "[VST3] loaded '%s' (%s), in %d ch / out '%s' %d ch (%zu output bus(es)), latency %d samples",
	     provider->getClassInfo().name().c_str(), path.c_str(), inChannels, outNames[outBus].c_str(), outChannels,
	     outNames.size(), latencySamples());
	return true;
}

void Vst3Host::shutdownLocked()
{
	/* logged so a shutdown that stops inside a plug-in can be traced to it */
	const std::string name = provider ? provider->getClassInfo().name() : std::string();
	if (module)
		blog(LOG_INFO, "[VST3] releasing '%s'", name.c_str());
	const bool hadModule = module != nullptr;
	isLoaded = false;
	if (processor)
		processor->setProcessing(false);
	if (component)
		component->setActive(false);
	data.unprepare();
	if (editController)
		editController->setComponentHandler(nullptr);
	handler.clear();
	processor = nullptr;
	editController = nullptr;
	component = nullptr;
	provider = nullptr; // terminates & disconnects component/controller
	module = nullptr;
	modulePath.clear();
	loadedUid.clear();
	inChannels = outChannels = 0;
	outChannelsShared = 0;
	latencyShared = 0;
	outBus = 0;
	extraMask = 0;
	extraChannels.clear();
	outNames.clear();
	if (hadModule)
		blog(LOG_INFO, "[VST3] released '%s'", name.c_str());
}

void Vst3Host::unload()
{
	std::lock_guard<std::mutex> g(lock);
	if (module)
		shutdownLocked();
}

bool Vst3Host::process(float **planes, uint32_t frames, int channels)
{
	std::unique_lock<std::mutex> g(lock, std::try_to_lock);
	if (!g.owns_lock() || !isLoaded || !frames)
		return false;

	AudioBusBuffers *in = hasInput ? data.inputs : nullptr;
	AudioBusBuffers *out = data.outputs;
	uint32_t done = 0;
	const uint64_t t0 = os_gettime_ns();
	while (done < frames) {
		const int32 n = (int32)std::min<uint32_t>(frames - done, kMaxBlock);

		if (in) {
			if (inChannels == 1 && channels >= 2) {
				/* mono plug-in on stereo OBS: feed it both sides */
				float *dst = in[0].channelBuffers32[0];
				for (int32 i = 0; i < n; i++)
					dst[i] = 0.5f * (planes[0][done + i] + planes[1][done + i]);
			} else {
				for (int c = 0; c < inChannels; c++) {
					const int src = std::min(c, channels - 1); // mono OBS -> stereo plugin: duplicate
					std::memcpy(in[0].channelBuffers32[c], planes[src] + done, n * sizeof(float));
				}
			}
			in[0].silenceFlags = 0;
		}

		inChanges.clearQueue();
		handler.drain(inChanges);
		data.numSamples = n;
		/* position of this block's first sample (advanced after processing) */
		context.tempo = tempoShared.load();
		/* running musical position: a tempo change moves on from where it is, instead of
		 * re-scaling the whole history (which would jump tempo-synced LFOs and delays) */
		context.projectTimeMusic = ppq;
		context.barPositionMusic = std::floor(context.projectTimeMusic / 4.0) * 4.0; /* 4/4 */
		context.continousTimeSamples = context.projectTimeSamples;
		context.systemTime = (int64)os_gettime_ns();
		for (int32 b = 0; b < data.numOutputs; b++)
			out[b].silenceFlags = 0;

		if (processor->process(data) != kResultOk)
			return false; /* caller decides (dry mix must not add the dry signal twice) */
		context.projectTimeSamples += n;
		ppq += (double)n / rate * context.tempo / 60.0;
		if (handler.latencyChanged.exchange(false))
			latencyShared = (int)processor->getLatencySamples();
		/* a channel flagged silent may not have been written: it is silence */
		for (int32 b = 0; b < data.numOutputs; b++) {
			if (!out[b].silenceFlags || !out[b].channelBuffers32)
				continue;
			for (int32 c = 0; c < out[b].numChannels && c < 64; c++)
				if ((out[b].silenceFlags >> c) & 1)
					std::memset(out[b].channelBuffers32[c], 0, n * sizeof(float));
		}
		{
			const int copy = std::min(outChannels, channels);
			for (int c = 0; c < copy; c++)
				std::memcpy(planes[c] + done, out[outBus].channelBuffers32[c], n * sizeof(float));
			/* mono bus on stereo OBS: put it in both channels */
			for (int c = copy; c < channels && outChannels == 1; c++)
				std::memcpy(planes[c] + done, out[outBus].channelBuffers32[0], n * sizeof(float));
			/* stereo plugin on a mono-to-many layout is impossible here; if OBS has more
			 * channels than the plugin outputs, they pass through unchanged. */

			/* extra output buses are summed in (e.g. every SYNCROOM member output) */
			for (size_t b = 0; b < extraChannels.size(); b++) {
				const int bc = extraChannels[b];
				if (!bc || !out[b].channelBuffers32)
					continue;
				for (int c = 0; c < std::max(copy, outChannels == 1 ? channels : copy); c++) {
					const float *src = out[b].channelBuffers32[std::min(c, bc - 1)];
					float *dst = planes[c] + done;
					for (int32 i = 0; i < n; i++)
						dst[i] += src[i];
				}
			}
		}
		done += (uint32_t)n;
	}
	/* how much of the block's duration the plug-in took (shown in the filter properties) */
	const uint64_t t1 = os_gettime_ns();
	const double load = (double)(t1 - t0) / (frames * 1e9 / rate);
	loadAvg = loadAvg.load() * 0.98 + load * 0.02;
	if (load > loadMax.load() || t1 - loadPeakTime > 5000000000ULL) { /* peak of the last ~5 s */
		loadMax = load;
		loadPeakTime = t1;
	}
	return true;
}

/* ------------------------------------------------------------------------------------------ */
/* State                                                                                       */

static void stream_to_vector(MemoryStream &s, std::vector<char> &out)
{
	int64 size = 0;
	s.seek(0, IBStream::kIBSeekEnd, &size);
	out.assign(s.getData(), s.getData() + size);
}

bool Vst3Host::getState(std::vector<char> &comp, std::vector<char> &ctrl)
{
	/* Never wait long: a plug-in blocked in process() (e.g. waiting on another program) must not
	 * freeze the UI on every save. Keep the previously saved state instead. */
	std::unique_lock<std::mutex> g(lock, std::defer_lock);
	for (int i = 0; i < 100 && !g.try_lock(); i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	if (!g.owns_lock() || !isLoaded)
		return false;
	/* Edits made in the editor reach the processor only with audio. If none flowed since
	 * (filter or source inactive), they would be missing from the saved state: hand them
	 * over now with a parameter-only call (numSamples 0, allowed by VST3). */
	inChanges.clearQueue();
	handler.drain(inChanges);
	if (inChanges.getParameterCount() > 0) {
		const int32 n = data.numSamples;
		data.numSamples = 0;
		processor->process(data);
		data.numSamples = n;
		inChanges.clearQueue();
	}
	MemoryStream cs;
	if (component->getState(&cs) != kResultOk)
		return false;
	stream_to_vector(cs, comp);
	ctrl.clear();
	if (editController && FUnknownPtr<IComponent>(editController).getInterface() != component.get()) {
		MemoryStream es;
		if (editController->getState(&es) == kResultOk)
			stream_to_vector(es, ctrl);
	}
	return true;
}

bool Vst3Host::setState(const std::vector<char> &comp, const std::vector<char> &ctrl)
{
	std::lock_guard<std::mutex> g(lock);
	if (!isLoaded || comp.empty())
		return false;
	processor->setProcessing(false);
	MemoryStream cs((void *)comp.data(), (TSize)comp.size());
	bool ok = component->setState(&cs) == kResultOk;
	if (editController) {
		cs.seek(0, IBStream::kIBSeekSet, nullptr);
		editController->setComponentState(&cs);
		if (!ctrl.empty()) {
			MemoryStream es((void *)ctrl.data(), (TSize)ctrl.size());
			editController->setState(&es);
		}
	}
	latencyShared = (int)processor->getLatencySamples(); /* a preset can change it */
	processor->setProcessing(true);
	return ok;
}

/* ------------------------------------------------------------------------------------------ */
/* Scanning                                                                                    */

static std::vector<std::string> module_paths()
{
	std::vector<std::string> paths = VST3::Hosting::Module::getModulePaths();

	if (const char *env = getenv("VST3_PATH")) {
		namespace fs = std::filesystem;
#ifdef _WIN32
		const char sep = ';';
#else
		const char sep = ':';
#endif
		std::string list(env);
		size_t pos = 0;
		while (pos <= list.size()) {
			size_t next = list.find(sep, pos);
			std::string dir = list.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
			std::error_code ec;
			if (!dir.empty() && fs::is_directory(dir, ec)) {
				for (auto it = fs::recursive_directory_iterator(
					     dir, fs::directory_options::follow_directory_symlink, ec);
				     it != fs::recursive_directory_iterator(); it.increment(ec)) {
					if (ec)
						break;
					if (it->path().extension() == ".vst3") {
						paths.push_back(it->path().string());
						it.disable_recursion_pending();
					}
				}
			}
			if (next == std::string::npos)
				break;
			pos = next + 1;
		}
	}
	return paths;
}

struct ModuleCacheEntry {
	std::filesystem::file_time_type mtime;
	std::vector<Vst3PluginEntry> classes;
};
static std::mutex g_scan_mutex;
static std::map<std::string, ModuleCacheEntry> g_scan_cache;

/* Path of the binary inside a bundle (for the modification time), or the path itself. */
static std::filesystem::file_time_type module_mtime(const std::string &path)
{
	namespace fs = std::filesystem;
	std::error_code ec;
	auto t = fs::last_write_time(path, ec);
	if (fs::is_directory(path, ec)) {
		for (auto it = fs::recursive_directory_iterator(path, ec); it != fs::recursive_directory_iterator();
		     it.increment(ec)) {
			if (ec)
				break;
			if (it->is_regular_file(ec))
				t = std::max(t, it->last_write_time(ec));
		}
	}
	return t;
}

std::vector<Vst3PluginEntry> vst3_scan_plugins()
{
	std::lock_guard<std::mutex> g(g_scan_mutex);
	std::set<std::string> seen;
	std::vector<Vst3PluginEntry> result;

	for (auto &p : module_paths()) {
		std::error_code ec;
		std::string canon = std::filesystem::weakly_canonical(p, ec).string();
		if (!seen.insert(ec ? p : canon).second)
			continue;

		const auto mtime = module_mtime(p);
		auto it = g_scan_cache.find(p);
		if (it == g_scan_cache.end() || it->second.mtime != mtime) {
			ModuleCacheEntry entry{mtime, {}};
			std::string err;
			const std::string stem = std::filesystem::path(p).stem().string();
			/* loaded through the same map as the filters: it stays loaded (no ExitDll /
			 * FreeLibrary on the UI thread right after the scan - see above), and a module
			 * already in use is inspected as it is */
			auto mod = keep_module(p, err);
			if (mod) {
				for (auto &ci : mod->getFactory().classInfos()) {
					if (ci.category() == kVstAudioEffectClass)
						entry.classes.push_back({ci.name(), stem, p, ci.ID().toString()});
				}
				blog(LOG_INFO, "[VST3] scanned '%s': %zu effect(s)", p.c_str(), entry.classes.size());
			} else {
				blog(LOG_WARNING, "[VST3] could not inspect '%s': %s", p.c_str(), err.c_str());
			}
			it = g_scan_cache.insert_or_assign(p, std::move(entry)).first;
		}
		result.insert(result.end(), it->second.classes.begin(), it->second.classes.end());
	}

	std::sort(result.begin(), result.end(), [](const Vst3PluginEntry &a, const Vst3PluginEntry &b) {
		return a.name != b.name ? a.name < b.name : a.module < b.module;
	});
	return result;
}
