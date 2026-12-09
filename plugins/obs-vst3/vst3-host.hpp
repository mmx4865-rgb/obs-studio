/******************************************************************************
    VST 3 host for OBS audio filters.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"
#include "public.sdk/source/vst/hosting/processdata.h"

/* Receives parameter edits from the plugin's controller/editor (UI thread) and hands them to
 * the processor on the audio thread. */
class Vst3ComponentHandler : public Steinberg::Vst::IComponentHandler {
public:
	Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID) override { return Steinberg::kResultOk; }
	Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID id,
						  Steinberg::Vst::ParamValue value) override;
	Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID) override { return Steinberg::kResultOk; }
	Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override;

	Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void **obj) override;
	Steinberg::uint32 PLUGIN_API addRef() override { return 1; }
	Steinberg::uint32 PLUGIN_API release() override { return 1; }

	/* Audio thread: move pending edits into `out`. Never blocks. */
	void drain(Steinberg::Vst::ParameterChanges &out);
	/* drops edits not applied yet (a plug-in being unloaded: they are for its parameters) */
	void clear()
	{
		std::lock_guard<std::mutex> g(mutex);
		pending.clear();
	}

	std::atomic<bool> latencyChanged{false};

private:
	std::mutex mutex;
	std::vector<std::pair<Steinberg::Vst::ParamID, Steinberg::Vst::ParamValue>> pending;
};

class Vst3Host {
public:
	Vst3Host();
	~Vst3Host();

	/* UI thread. Returns false and fills `error` on failure. `classUid` picks one plug-in inside a
	 * module that contains several (e.g. a Waves WaveShell); empty = first audio effect. */
	bool load(const std::string &path, const std::string &classUid, double sampleRate, int obsChannels,
		  std::string &error, int outputBus = 0, uint64_t extraOutputs = 0);
	void unload();

	bool loaded() const { return isLoaded.load(); }
	const std::string &path() const { return modulePath; }
	const std::string &classUid() const { return loadedUid; }
	/* Audio output buses the plug-in offers (names), and the one feeding OBS. */
	const std::vector<std::string> &outputBusNames() const { return outNames; }
	int outputBus() const { return outBus; }
	/* Further output buses mixed into the selected one (bit i = bus i). */
	uint64_t extraOutputs() const { return extraMask; }
	/* channels the plug-in writes into OBS's planes (mono plug-ins fill every channel) */
	/* Share of real time the plug-in needs (1.0 = 100 %): smoothed average and recent peak. */
	double loadAverage() const { return loadAvg.load(); }
	double loadPeak() const { return loadMax.load(); }
	/* read by the audio thread while the UI thread may reload: a copy kept atomic */
	int writtenChannels(int obsChannels) const
	{
		const int oc = outChannelsShared.load();
		return oc == 1 ? obsChannels : std::min(oc, obsChannels);
	}
	std::string pluginName() const;
	int latencySamples() const;
	/* Latency as last reported by the plug-in, readable from any thread without calling it
	 * (followed on the audio thread when the plug-in announces a change). */
	int latencyCached() const { return latencyShared.load(); }
	/* Transport the plug-in sees, like a DAW project (default 120 BPM, 4/4): tempo-synced
	 * delays, LFOs and pre-delays need it. Any thread. */
	void setTempo(double bpm) { tempoShared = bpm > 0.0 ? bpm : 120.0; }

	/* State as opaque byte blobs (component + controller). UI thread. */
	bool getState(std::vector<char> &component, std::vector<char> &controller);
	bool setState(const std::vector<char> &component, const std::vector<char> &controller);

	/* Audio thread. Planar float32, processed in place. Never blocks: if the plugin is being
	 * (un)loaded the audio passes through untouched and false is returned. */
	bool process(float **planes, uint32_t frames, int channels);

	Steinberg::IPtr<Steinberg::Vst::IEditController> controller() const { return editController; }

	static constexpr int kMaxBlock = 4096;

private:
	bool setupBuses(int obsChannels, int wantOutBus, uint64_t wantExtra);
	void shutdownLocked();

	std::mutex lock;
	std::atomic<bool> isLoaded{false};
	std::string modulePath;
	std::string loadedUid;
	double rate = 48000.0;

	VST3::Hosting::Module::Ptr module;
	Steinberg::IPtr<Steinberg::Vst::PlugProvider> provider;
	Steinberg::IPtr<Steinberg::Vst::IComponent> component;
	Steinberg::IPtr<Steinberg::Vst::IAudioProcessor> processor;
	Steinberg::IPtr<Steinberg::Vst::IEditController> editController;
	Vst3ComponentHandler handler;

	Steinberg::Vst::HostProcessData data;
	Steinberg::Vst::ParameterChanges inChanges;
	Steinberg::Vst::ProcessContext context{};
	double ppq = 0.0; /* musical position (quarter notes) of the next block, audio thread */
	int inChannels = 0;
	int outChannels = 0; /* channels of the selected output bus */
	std::atomic<int> outChannelsShared{0};
	int outBus = 0;      /* selected output bus */
	uint64_t extraMask = 0; /* extra output buses summed into it */
	std::vector<int> extraChannels; /* channel count per output bus (0 = unused) */
	std::vector<std::string> outNames;
	bool hasInput = false;
	std::atomic<int> latencyShared{0};
	std::atomic<double> tempoShared{120.0};
	std::atomic<double> loadAvg{0.0};
	std::atomic<double> loadMax{0.0};
	uint64_t loadPeakTime = 0;
};

/* Call once at module load / unload. */
void vst3_host_global_init();
void vst3_host_global_free();

struct Vst3PluginEntry {
	std::string name;   // plug-in (class) name, e.g. "RVox Mono"
	std::string module; // file name of the module, e.g. "WaveShell1-VST3 15.0_x64"
	std::string path;   // module path
	std::string uid;    // class UID
};

/* Every audio-effect class in every VST3 module found in the standard VST3 locations for this OS
 * plus $VST3_PATH. Modules are inspected once and cached (by path + modification time). */
std::vector<Vst3PluginEntry> vst3_scan_plugins();
