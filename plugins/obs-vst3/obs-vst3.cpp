/******************************************************************************
    VST 3.x audio filter for OBS Studio.
    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    The VST 3 SDK is (c) Steinberg Media Technologies GmbH, MIT licensed.
******************************************************************************/
#include <obs-module.h>

#include <QApplication>
#include <QBoxLayout>
#include <QByteArray>
#include <QPointer>
#include <QThread>

#include <atomic>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <map>
#include <chrono>
#include <thread>
#include <vector>

#include "vst3-editor.hpp"
#include "vst3-host.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-vst3", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "VST 3.x Plug-in filter";
}

#define S_PLUGIN "plugin"           /* "<module path>|<class uid>" */
#define S_PLUGIN_PATH "plugin_path" /* legacy (module path only) */
#define S_OUTPUT_BUS "output_bus" /* which of the plug-in's output buses feeds OBS */
#define S_EXTRA_OUT "extra_out_" /* + bus index: also mix this output bus in */
#define S_DRY_MIX "dry_mix" /* add the unprocessed input to the plug-in's output */
#define S_ASYNC "async" /* with dry mix: run the plug-in on its own thread, never delaying the dry signal */
#define S_TEMPO "tempo" /* BPM the plug-in sees (tempo-synced delays, LFOs, pre-delays) */
#define S_STATE_PATH "state_path" /* plugin id the saved state belongs to */
#define S_STATE_COMPONENT "state_component"
#define S_STATE_CONTROLLER "state_controller"
#define P_OPEN "open_editor"
#define P_CLOSE "close_editor"
#define P_STATUS "status"

/* Plug-ins shipped with StudioPulse (data/obs-plugins/obs-vst3/vst3/...): each is a filter of its
 * own in the filter list, with the plug-in fixed (no plug-in list, no routing options). */
struct bundled_plugin {
	const char *id;       /* source id */
	const char *name_key; /* locale key of the filter name */
	const char *file;     /* module file under the data folder */
};
static const bundled_plugin k_bundled[] = {
	{"pulse_ns1_filter", "PulseNS1", "vst3/PulseNS1.vst3"},
	{"pulse_deq_filter", "PulseDEQ", "vst3/PulseDEQ.vst3"},
	{"pulse_req_filter", "PulseREQ", "vst3/PulseREQ.vst3"},
	{"pulse_2a_filter", "Pulse2A", "vst3/Pulse-2A.vst3"},
	{"pulse_73eq_filter", "Pulse73EQ", "vst3/Pulse73EQ.vst3"},
	{"pulse_p1_limiter_filter", "P1Limiter", "vst3/P1Limiter.vst3"},
};

static const bundled_plugin *find_bundled(const char *id)
{
	for (auto &b : k_bundled)
		if (id && strcmp(b.id, id) == 0)
			return &b;
	return nullptr;
}

struct vst3_filter {
	obs_source_t *source = nullptr;
	const bundled_plugin *bundled = nullptr; /* a StudioPulse plug-in filter */
	std::string bundled_path;                /* its module in the install ("" = file missing) */
	Vst3Host host;
	QPointer<Vst3EditorWindow> editor;   /* its own window */
	QPointer<Vst3EditorWindow> embedded; /* shown inside the filters dialog */
	QPointer<QWidget> embed_parent;      /* where the dialog wants it shown */
	std::string error;
	/* UI thread: a passing problem (no editor window) - shown, but the plug-in still works */
	std::string notice;
	std::atomic<bool> destroyed{false}; /* destroy ran: `source` is gone, teardown is queued */
	std::atomic<bool> dry_mix{false};
	std::vector<float> dry[MAX_AUDIO_CHANNELS]; // audio thread only

	/* Asynchronous mode: the audio thread hands its input to `worker` and mixes in whatever the
	 * plug-in has already produced, so a plug-in that blocks (e.g. SYNCROOM VST Bridge waiting on
	 * the SYNCROOM app) never holds back the dry signal or the source's thread. */
	std::atomic<bool> async{false};
	std::thread worker;
	std::atomic<bool> worker_running{false}; /* worker_main has not returned yet */
	std::mutex q_mutex;
	std::condition_variable q_cv;
	bool q_stop = false;
	int q_channels = 0;
	std::deque<float> in_q[MAX_AUDIO_CHANNELS];
	std::deque<float> out_q[MAX_AUDIO_CHANNELS];
	std::vector<float> wet[MAX_AUDIO_CHANNELS]; // audio thread only
};

static void worker_main(vst3_filter *f)
{
	struct Running {
		vst3_filter *f;
		~Running() { f->worker_running = false; }
	} running{f};
	std::vector<float> buf[MAX_AUDIO_CHANNELS];
	std::unique_lock<std::mutex> g(f->q_mutex);
	for (;;) {
		f->q_cv.wait(g, [f] { return f->q_stop || !f->in_q[0].empty(); });
		if (f->q_stop)
			return;
		const int ch = f->q_channels;
		const size_t n = f->in_q[0].size();
		float *planes[MAX_AUDIO_CHANNELS] = {};
		for (int c = 0; c < ch; c++) {
			buf[c].assign(f->in_q[c].begin(), f->in_q[c].begin() + n);
			f->in_q[c].erase(f->in_q[c].begin(), f->in_q[c].begin() + n);
			planes[c] = buf[c].data();
		}
		g.unlock();
		if (!f->host.process(planes, (uint32_t)n, ch)) {
			for (int c = 0; c < ch; c++)
				std::fill(buf[c].begin(), buf[c].end(), 0.0f);
		} else {
			/* channels the plug-in does not write still hold the input: it is mixed in as
			 * the dry signal already, so they must not carry it a second time */
			for (int c = f->host.writtenChannels(ch); c < ch; c++)
				std::fill(buf[c].begin(), buf[c].end(), 0.0f);
		}
		g.lock();
		for (int c = 0; c < ch; c++)
			f->out_q[c].insert(f->out_q[c].end(), buf[c].begin(), buf[c].end());
	}
}

/* false: the plug-in is still blocked inside process() after `wait_ms` (e.g. a bridge waiting
 * forever on its app); the worker is left running, detached, and `f` must then be kept alive */
static bool stop_worker(vst3_filter *f, int wait_ms = -1)
{
	if (!f->worker.joinable())
		return true;
	{
		std::lock_guard<std::mutex> g(f->q_mutex);
		f->q_stop = true;
	}
	f->q_cv.notify_all();
	if (wait_ms >= 0) {
		for (int t = 0; f->worker_running && t < wait_ms; t += 10)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		if (f->worker_running) {
			f->worker.detach();
			return false;
		}
	}
	f->worker.join();
	std::lock_guard<std::mutex> g(f->q_mutex);
	f->q_stop = false;
	for (auto &q : f->in_q)
		q.clear();
	for (auto &q : f->out_q)
		q.clear();
	return true;
}

static void start_worker(vst3_filter *f)
{
	if (!f->worker.joinable()) {
		f->worker_running = true;
		f->worker = std::thread(worker_main, f);
	}
}

/* Runs `fn` on the Qt UI thread (synchronously when already there). */
template<typename F> static void run_on_ui(F &&fn, bool wait)
{
	if (!qApp || QThread::currentThread() == qApp->thread()) {
		fn();
		return;
	}
	QMetaObject::invokeMethod(qApp, std::forward<F>(fn),
				  wait ? Qt::BlockingQueuedConnection : Qt::QueuedConnection);
}

static void close_embedded(vst3_filter *f)
{
	if (f->embedded) {
		Vst3EditorWindow *w = f->embedded;
		f->embedded = nullptr;
		delete w; // detaches the view
	}
}

static void close_window(vst3_filter *f)
{
	if (f->editor) {
		Vst3EditorWindow *w = f->editor;
		f->editor = nullptr; // first: the closed() handler must not show it embedded again
		w->close();          // detaches the view; WA_DeleteOnClose frees the window
	}
}

static void close_editor(vst3_filter *f)
{
	close_window(f);
	close_embedded(f);
}

/* Shows the plug-in inside the filters dialog when the dialog asked for it, unless it is open
 * in its own window (many plug-ins cannot show two views at once). */
static void open_embedded(vst3_filter *f)
{
	if (!f->embed_parent || f->embedded || f->editor || !f->host.loaded())
		return;
	auto *w = new Vst3EditorWindow(f->host.controller(), QString(), f->embed_parent);
	if (!w->open()) {
		delete w;
		return;
	}
	f->embedded = w;
	if (auto *l = qobject_cast<QBoxLayout *>(f->embed_parent->layout()))
		l->addWidget(w, 0, Qt::AlignLeft | Qt::AlignTop);
	w->show();
}

static std::vector<char> from_b64(const char *s)
{
	QByteArray b = QByteArray::fromBase64(QByteArray(s ? s : ""));
	return std::vector<char>(b.begin(), b.end());
}

static std::string to_b64(const std::vector<char> &v)
{
	return QByteArray(v.data(), (qsizetype)v.size()).toBase64().toStdString();
}

static std::string make_id(const std::string &path, const std::string &uid)
{
	return uid.empty() ? path : path + "|" + uid;
}

static void split_id(const std::string &id, std::string &path, std::string &uid)
{
	const size_t bar = id.rfind('|');
	path = bar == std::string::npos ? id : id.substr(0, bar);
	uid = bar == std::string::npos ? std::string() : id.substr(bar + 1);
}

static uint64_t extra_outputs(obs_data_t *settings)
{
	uint64_t mask = 0;
	for (int i = 0; i < 64; i++) {
		const std::string key = S_EXTRA_OUT + std::to_string(i);
		if (obs_data_has_user_value(settings, key.c_str()) && obs_data_get_bool(settings, key.c_str()))
			mask |= 1ULL << i;
	}
	return mask;
}

/* The selected plug-in: new "plugin" setting, or a legacy module-only "plugin_path". */
static std::string selected_id(obs_data_t *settings)
{
	std::string id = obs_data_get_string(settings, S_PLUGIN);
	if (id.empty())
		id = obs_data_get_string(settings, S_PLUGIN_PATH);
	return id;
}

/* The plug-in this filter runs: the bundled one, or the one chosen in the settings. */
static std::string plugin_id(const vst3_filter *f, obs_data_t *settings)
{
	if (f->bundled)
		return f->bundled_path;
	return selected_id(settings);
}

static const char *vst3_name(void *)
{
	return obs_module_text("Vst3Plugin");
}

static const char *bundled_name(void *type_data)
{
	return obs_module_text(static_cast<const bundled_plugin *>(type_data)->name_key);
}

static void vst3_update_ui(vst3_filter *f, obs_data_t *settings);

/* Plug-in load/unload and the editor must stay on the UI thread, also when settings are changed
 * from another thread (e.g. obs-websocket). */
static void vst3_update(void *data, obs_data_t *settings)
{
	auto *f = static_cast<vst3_filter *>(data);
	f->host.setTempo(obs_data_get_double(settings, S_TEMPO));
	if (!qApp || QThread::currentThread() == qApp->thread()) {
		vst3_update_ui(f, settings);
		return;
	}
	/* Not waiting for it: the caller's thread may be one the UI thread itself waits for
	 * (obs-websocket's pool while it shuts down, a script on the graphics thread), which
	 * would hang OBS. Queued in order, so it runs before a later destroy's teardown. */
	obs_data_addref(settings);
	run_on_ui(
		[f, settings]() {
			if (!f->destroyed)
				vst3_update_ui(f, settings);
			obs_data_release(settings);
		},
		false);
}

static void vst3_update_ui(vst3_filter *f, obs_data_t *settings)
{
	f->dry_mix = obs_data_get_bool(settings, S_DRY_MIX);
	const bool want_async = f->dry_mix && obs_data_get_bool(settings, S_ASYNC);
	if (want_async)
		start_worker(f);
	f->async = want_async;
	if (!want_async)
		stop_worker(f);
	const std::string id = plugin_id(f, settings);
	std::string path, uid;
	split_id(id, path, uid);

	if (path.empty()) {
		close_editor(f);
		f->host.unload();
		f->error = f->bundled ? "Err.BundledMissing" : "";
		return;
	}
	int out_bus = (int)obs_data_get_int(settings, S_OUTPUT_BUS);
	uint64_t extra = extra_outputs(settings) & ~(1ULL << (out_bus & 63));
	const bool same_plugin = f->host.loaded() && f->host.path() == path && (uid.empty() || f->host.classUid() == uid);
	if (same_plugin) {
		/* compare like the host applies it: buses the plug-in does not have are ignored */
		const size_t nbus = f->host.outputBusNames().size();
		if (out_bus < 0 || (size_t)out_bus >= nbus)
			out_bus = 0;
		if (nbus < 64)
			extra &= (1ULL << nbus) - 1;
		extra &= ~(1ULL << (out_bus & 63));
	}
	if (same_plugin && f->host.outputBus() == out_bus && f->host.extraOutputs() == extra)
		return;

	/* Only the output bus changed: reconnect, keeping the plug-in's current state. */
	if (same_plugin) {
		std::vector<char> comp, ctrl;
		const bool had_state = f->host.getState(comp, ctrl);
		close_editor(f);
		audio_t *a = obs_get_audio();
		f->error.clear();
		f->notice.clear();
		if (!f->host.load(path, uid, (double)audio_output_get_sample_rate(a), (int)audio_output_get_channels(a),
				  f->error, out_bus, extra)) {
			blog(LOG_WARNING, "[VST3] '%s': %s (%s)", path.c_str(), obs_module_text(f->error.c_str()), f->error.c_str());
			return;
		}
		if (had_state)
			f->host.setState(comp, ctrl);
		open_embedded(f);
		return;
	}

	close_editor(f);
	audio_t *audio = obs_get_audio();
	const double rate = (double)audio_output_get_sample_rate(audio);
	const int channels = (int)audio_output_get_channels(audio);

	f->error.clear();
	f->notice.clear();
	if (!f->host.load(path, uid, rate, channels, f->error, out_bus, extra)) {
		blog(LOG_WARNING, "[VST3] '%s': %s (%s)", path.c_str(), obs_module_text(f->error.c_str()), f->error.c_str());
		return;
	}

	/* Restore the saved state only if it belongs to this plug-in (same module and class). */
	const std::string state_id = obs_data_get_string(settings, S_STATE_PATH);
	std::string state_path, state_uid;
	split_id(state_id, state_path, state_uid);
	/* a bundled plug-in moves with the install folder: its state is matched by class only */
	const bool bundled_match = f->bundled && !state_uid.empty() && state_uid == f->host.classUid();
	if (state_id == id || state_id == make_id(path, f->host.classUid()) || bundled_match) {
		auto comp = from_b64(obs_data_get_string(settings, S_STATE_COMPONENT));
		auto ctrl = from_b64(obs_data_get_string(settings, S_STATE_CONTROLLER));
		if (!comp.empty())
			f->host.setState(comp, ctrl);
	}
	open_embedded(f);
}

static void embed_editor_proc(void *data, calldata_t *cd)
{
	auto *f = static_cast<vst3_filter *>(data);
	auto *parent = static_cast<QWidget *>(calldata_ptr(cd, "parent"));
	if (f->embed_parent != parent)
		close_embedded(f);
	f->embed_parent = parent;
	open_embedded(f);
}

static void release_editor_proc(void *data, calldata_t *)
{
	auto *f = static_cast<vst3_filter *>(data);
	f->embed_parent = nullptr;
	close_embedded(f);
}

static void latency_proc(void *data, calldata_t *cd)
{
	auto *f = static_cast<vst3_filter *>(data);
	const bool counts = f && !f->destroyed && f->host.loaded() && !f->dry_mix && !f->async;
	calldata_set_int(cd, "samples", counts ? (long long)f->host.latencyCached() : 0);
}

static void vst3_defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, S_TEMPO, 120.0);
}

static void *vst3_create(obs_data_t *settings, obs_source_t *source)
{
	auto *f = new vst3_filter();
	f->source = source;
	f->bundled = find_bundled(obs_source_get_unversioned_id(source));
	if (f->bundled) {
		char *p = obs_module_file(f->bundled->file);
		if (p)
			f->bundled_path = p;
		else
			blog(LOG_WARNING, "[VST3] bundled plug-in '%s' is missing from the install", f->bundled->file);
		bfree(p);
	}
	vst3_update(f, settings); /* off the UI thread: applied there shortly after */

	/* The filters dialog shows the plug-in's own interface next to the filter list:
	 * embed_editor(parent) puts it into `parent` (a widget with a box layout), release_editor
	 * takes it out again. Called on the UI thread. */
	proc_handler_t *ph = obs_source_get_proc_handler(source);
	proc_handler_add(ph, "void embed_editor(in ptr parent)", embed_editor_proc, f);
	proc_handler_add(ph, "void release_editor()", release_editor_proc, f);
	/* Latency the plug-in adds to what comes out of this filter: send filters further down the
	 * chain use it to keep this path in time with the others (delay compensation, as in a DAW).
	 * 0 with the dry signal mixed in (that is not delayed). Any thread. */
	proc_handler_add(ph, "void get_latency(out int samples)", latency_proc, f);
	return f;
}

static void vst3_destroy(void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	f->destroyed = true;
	/* The editor and the plugin's GUI objects must be torn down on the UI thread, before the
	 * module is unloaded. filter_audio is no longer called once destroy runs. */
	run_on_ui(
		[f]() {
			/* a plug-in stuck in process() must not freeze OBS (deleting the filter, or
			 * quitting): after 3 s it is left as it is - its memory is not freed, as the
			 * blocked call still uses it */
			if (!stop_worker(f, 3000)) {
				blog(LOG_WARNING, "[vst3] '%s' did not return from processing: left loaded",
				     f->host.path().c_str());
				close_editor(f);
				return;
			}
			close_editor(f);
			delete f;
		},
		false);
}

static void vst3_save(void *data, obs_data_t *settings)
{
	auto *f = static_cast<vst3_filter *>(data);
	std::vector<char> comp, ctrl;
	if (f->host.loaded() && f->host.getState(comp, ctrl)) {
		obs_data_set_string(settings, S_STATE_PATH, make_id(f->host.path(), f->host.classUid()).c_str());
		obs_data_set_string(settings, S_STATE_COMPONENT, to_b64(comp).c_str());
		obs_data_set_string(settings, S_STATE_CONTROLLER, to_b64(ctrl).c_str());
	}
}

static struct obs_audio_data *vst3_filter_audio(void *data, struct obs_audio_data *audio)
{
	auto *f = static_cast<vst3_filter *>(data);
	const int channels = (int)audio_output_get_channels(obs_get_audio());
	float **planes = reinterpret_cast<float **>(audio->data);
	if (f->async && f->host.loaded()) {
		/* dry passes straight through; the plug-in output arrives from the worker */
		const uint32_t frames = audio->frames;
		{
			std::lock_guard<std::mutex> g(f->q_mutex);
			if (f->q_channels != channels) {
				for (auto &q : f->in_q)
					q.clear();
				for (auto &q : f->out_q)
					q.clear();
				f->q_channels = channels;
			}
			/* keep the plug-in path's delay bounded: drop what piled up while it was blocked */
			const size_t keep = (size_t)frames * 2;
			if (f->in_q[0].size() > keep * 8)
				for (int c = 0; c < channels; c++)
					f->in_q[c].erase(f->in_q[c].begin(), f->in_q[c].end() - keep);
			if (f->out_q[0].size() > frames + keep)
				for (int c = 0; c < channels; c++)
					f->out_q[c].erase(f->out_q[c].begin(), f->out_q[c].end() - (frames + keep));
			const size_t avail = std::min<size_t>(f->out_q[0].size(), frames);
			for (int c = 0; c < channels; c++) {
				if (!planes[c])
					continue;
				f->in_q[c].insert(f->in_q[c].end(), planes[c], planes[c] + frames);
				f->wet[c].assign(frames, 0.0f);
				std::copy(f->out_q[c].begin(), f->out_q[c].begin() + avail, f->wet[c].begin() + (frames - avail));
				f->out_q[c].erase(f->out_q[c].begin(), f->out_q[c].begin() + avail);
			}
		}
		f->q_cv.notify_one();
		for (int c = 0; c < channels; c++)
			if (planes[c])
				for (uint32_t i = 0; i < frames; i++)
					planes[c][i] += f->wet[c][i];
		return audio;
	}

	const bool dry = f->dry_mix && f->host.loaded();
	if (dry) {
		for (int c = 0; c < channels; c++)
			if (planes[c])
				f->dry[c].assign(planes[c], planes[c] + audio->frames);
	}
	const bool processed = f->host.process(planes, audio->frames, channels);
	if (dry && !processed) /* plug-in skipped this block: output just the dry signal */
		return audio;
	if (dry) {
		for (int c = f->host.writtenChannels(channels); c < channels; c++)
			if (planes[c])
				std::memset(planes[c], 0, audio->frames * sizeof(float)); /* not written: still the input */
		for (int c = 0; c < channels; c++)
			if (planes[c] && f->dry[c].size() == audio->frames)
				for (uint32_t i = 0; i < audio->frames; i++)
					planes[c][i] += f->dry[c][i];
	}
	return audio;
}

/* Name shown in the status line and the editor title: a bundled plug-in goes by the
 * StudioPulse name, whatever name the plug-in reports itself. */
static std::string display_name(const vst3_filter *f)
{
	if (f->bundled)
		return obs_module_text(f->bundled->name_key);
	return f->host.pluginName();
}

static void refresh_buttons(obs_properties_t *props, vst3_filter *f)
{
	const bool loaded = f && f->host.loaded();
	const bool open = f && f->editor;
	obs_property_set_visible(obs_properties_get(props, P_OPEN), loaded && !open);
	obs_property_set_visible(obs_properties_get(props, P_CLOSE), loaded && open);

	obs_property_t *status = obs_properties_get(props, P_STATUS);
	std::string text;
	if (f && !f->error.empty())
		text = std::string(obs_module_text("LoadFailed")) + ": " +
		       (f->error.rfind("Err.", 0) == 0 ? obs_module_text(f->error.c_str()) : f->error);
	else if (loaded) {
		char load[128];
		snprintf(load, sizeof(load), "%s: %.1f%% (%s %.1f%%)", obs_module_text("CpuLoad"),
			 f->host.loadAverage() * 100.0, obs_module_text("CpuPeak"), f->host.loadPeak() * 100.0);
		text = display_name(f) + "  |  " + obs_module_text("Latency") + ": " +
		       std::to_string(f->host.latencySamples()) + " " + obs_module_text("Samples") + "\n" + load;
		if (f->host.loadAverage() > 0.25 || f->host.loadPeak() > 0.8)
			text += std::string("\n") + obs_module_text("CpuHeavy");
		if (!f->notice.empty())
			text += "\n" + f->notice;
	}
	obs_property_set_description(status, text.c_str());
	obs_property_set_visible(status, !text.empty());
}

static bool open_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	if (!f || !f->host.loaded() || f->editor)
		return false;
	const char *name = obs_source_get_name(obs_filter_get_parent(f->source));
	QString title = QString::fromStdString(display_name(f));
	if (name)
		title += QString(" - ") + QString::fromUtf8(name);
	close_embedded(f); /* one view at a time: it moves to the window */
	auto *w = new Vst3EditorWindow(f->host.controller(), title);
	if (!w->open()) {
		delete w;
		/* not a load failure: the plug-in still runs, so keep the status (CPU, latency) */
		f->notice = obs_module_text("NoEditor");
		open_embedded(f);
	} else {
		f->notice.clear();
		f->editor = w;
		/* closed by the user: show it in the filters dialog again */
		QObject::connect(w, &Vst3EditorWindow::closed, w, [f, w]() {
			if (f->editor != w || f->destroyed)
				return;
			f->editor = nullptr;
			open_embedded(f);
			/* the buttons still say "Close Separate Window": show the right one */
			obs_source_update_properties(f->source);
		});
	}
	refresh_buttons(props, f);
	return true;
}

static bool close_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	if (f) {
		close_window(f);
		open_embedded(f); /* back into the filters dialog, if it is open */
	}
	refresh_buttons(props, f);
	return true;
}

static bool plugin_changed(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *)
{
	refresh_buttons(props, static_cast<vst3_filter *>(data));
	return true;
}

static obs_properties_t *vst3_properties(void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *list = obs_properties_add_list(props, S_PLUGIN, obs_module_text("Vst3Plugin"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(list, obs_module_text("SelectPlugin"), "");
	/* One entry per plug-in, so shells containing many plug-ins (Waves WaveShell) list them all.
	 * Same-named plug-ins from different files are told apart by the file name. */
	auto entries = vst3_scan_plugins();
	std::map<std::string, int> name_count;
	for (auto &e : entries)
		name_count[e.name]++;
	for (auto &e : entries) {
		std::string label = e.name;
		if (name_count[e.name] > 1 || e.name != e.module)
			label += "   [" + e.module + "]";
		obs_property_list_add_string(list, label.c_str(), make_id(e.path, e.uid).c_str());
	}
	obs_property_set_modified_callback2(list, plugin_changed, data);

	/* Plug-ins with several outputs (e.g. SYNCROOM VST Bridge): choose the one that feeds OBS. */
	if (f && f->host.loaded() && f->host.outputBusNames().size() > 1) {
		obs_property_t *outs = obs_properties_add_list(props, S_OUTPUT_BUS, obs_module_text("Output"),
							       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		const auto &names = f->host.outputBusNames();
		for (size_t i = 0; i < names.size(); i++)
			obs_property_list_add_int(outs, names[i].c_str(), (long long)i);

		/* Several outputs can be summed, e.g. every SYNCROOM member output without your own voice. */
		obs_properties_t *grp = obs_properties_create();
		for (size_t i = 0; i < names.size() && i < 64; i++) {
			const std::string key = S_EXTRA_OUT + std::to_string(i);
			obs_properties_add_bool(grp, key.c_str(), names[i].c_str());
		}
		obs_properties_add_group(props, "extra_outputs", obs_module_text("ExtraOutputs"), OBS_GROUP_NORMAL, grp);
	}

	obs_property_t *tempo = obs_properties_add_float(props, S_TEMPO, obs_module_text("Tempo"), 20.0, 300.0, 0.1);
	obs_property_float_set_suffix(tempo, " BPM");
	obs_property_set_long_description(tempo, obs_module_text("TempoTip"));

	obs_properties_add_bool(props, S_DRY_MIX, obs_module_text("DryMix"));
	obs_properties_add_bool(props, S_ASYNC, obs_module_text("Async"));

	obs_properties_add_button(props, P_OPEN, obs_module_text("OpenEditor"), open_clicked);
	obs_properties_add_button(props, P_CLOSE, obs_module_text("CloseEditor"), close_clicked);
	obs_property_t *status = obs_properties_add_text(props, P_STATUS, "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(status, true);

	refresh_buttons(props, f);
	return props;
}

static obs_properties_t *bundled_properties(void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button(props, P_OPEN, obs_module_text("OpenEditor"), open_clicked);
	obs_properties_add_button(props, P_CLOSE, obs_module_text("CloseEditor"), close_clicked);
	obs_property_t *status = obs_properties_add_text(props, P_STATUS, "", OBS_TEXT_INFO);
	obs_property_text_set_info_word_wrap(status, true);
	refresh_buttons(props, f);
	return props;
}

bool obs_module_load(void)
{
	vst3_host_global_init();

	struct obs_source_info info = {};
	info.id = "vst3_filter";
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_AUDIO;
	info.get_name = vst3_name;
	info.create = vst3_create;
	info.destroy = vst3_destroy;
	info.update = vst3_update;
	info.get_defaults = vst3_defaults;
	info.save = vst3_save;
	info.filter_audio = vst3_filter_audio;
	info.get_properties = vst3_properties;
	obs_register_source(&info);

	for (auto &b : k_bundled) {
		struct obs_source_info bi = info;
		bi.id = b.id;
		bi.type_data = const_cast<bundled_plugin *>(&b);
		bi.get_name = bundled_name;
		bi.get_properties = bundled_properties;
		/* not in this install (the macOS build has no StudioPulse plug-ins): keep the type so
		 * scenes made elsewhere still load (the filter shows why it is silent), but leave it
		 * out of the "add filter" menu */
		char *file = obs_module_file(b.file);
		if (!file)
			bi.output_flags |= OBS_SOURCE_CAP_DISABLED;
		bfree(file);
		obs_register_source(&bi);
	}
	return true;
}

void obs_module_unload(void)
{
	vst3_host_global_free();
}
