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
#include <QByteArray>
#include <QPointer>
#include <QThread>

#include <atomic>
#include <map>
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
#define S_STATE_PATH "state_path" /* plugin id the saved state belongs to */
#define S_STATE_COMPONENT "state_component"
#define S_STATE_CONTROLLER "state_controller"
#define P_OPEN "open_editor"
#define P_CLOSE "close_editor"
#define P_STATUS "status"

struct vst3_filter {
	obs_source_t *source = nullptr;
	Vst3Host host;
	QPointer<Vst3EditorWindow> editor;
	std::string error;
	std::atomic<bool> dry_mix{false};
	std::vector<float> dry[MAX_AUDIO_CHANNELS]; // audio thread only
};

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

static void close_editor(vst3_filter *f)
{
	if (f->editor) {
		f->editor->close(); // detaches the view; WA_DeleteOnClose frees the window
		f->editor = nullptr;
	}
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

static const char *vst3_name(void *)
{
	return obs_module_text("Vst3Plugin");
}

static void vst3_update(void *data, obs_data_t *settings)
{
	auto *f = static_cast<vst3_filter *>(data);
	f->dry_mix = obs_data_get_bool(settings, S_DRY_MIX);
	const std::string id = selected_id(settings);
	std::string path, uid;
	split_id(id, path, uid);

	if (path.empty()) {
		close_editor(f);
		f->host.unload();
		f->error.clear();
		return;
	}
	const int out_bus = (int)obs_data_get_int(settings, S_OUTPUT_BUS);
	uint64_t extra = extra_outputs(settings) & ~(1ULL << (out_bus & 63));
	const bool same_plugin = f->host.loaded() && f->host.path() == path && (uid.empty() || f->host.classUid() == uid);
	if (same_plugin && f->host.outputBus() == out_bus && f->host.extraOutputs() == extra)
		return;

	/* Only the output bus changed: reconnect, keeping the plug-in's current state. */
	if (same_plugin) {
		std::vector<char> comp, ctrl;
		const bool had_state = f->host.getState(comp, ctrl);
		close_editor(f);
		audio_t *a = obs_get_audio();
		f->error.clear();
		if (!f->host.load(path, uid, (double)audio_output_get_sample_rate(a), (int)audio_output_get_channels(a),
				  f->error, out_bus, extra)) {
			blog(LOG_WARNING, "[VST3] '%s': %s", path.c_str(), f->error.c_str());
			return;
		}
		if (had_state)
			f->host.setState(comp, ctrl);
		return;
	}

	close_editor(f);
	audio_t *audio = obs_get_audio();
	const double rate = (double)audio_output_get_sample_rate(audio);
	const int channels = (int)audio_output_get_channels(audio);

	f->error.clear();
	if (!f->host.load(path, uid, rate, channels, f->error, out_bus, extra)) {
		blog(LOG_WARNING, "[VST3] '%s': %s", path.c_str(), f->error.c_str());
		return;
	}

	/* Restore the saved state only if it belongs to this plug-in (same module and class). */
	const std::string state_id = obs_data_get_string(settings, S_STATE_PATH);
	if (state_id == id || state_id == make_id(path, f->host.classUid())) {
		auto comp = from_b64(obs_data_get_string(settings, S_STATE_COMPONENT));
		auto ctrl = from_b64(obs_data_get_string(settings, S_STATE_CONTROLLER));
		if (!comp.empty())
			f->host.setState(comp, ctrl);
	}
}

static void *vst3_create(obs_data_t *settings, obs_source_t *source)
{
	auto *f = new vst3_filter();
	f->source = source;
	run_on_ui([&]() { vst3_update(f, settings); }, true);
	return f;
}

static void vst3_destroy(void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	/* The editor and the plugin's GUI objects must be torn down on the UI thread, before the
	 * module is unloaded. filter_audio is no longer called once destroy runs. */
	run_on_ui(
		[f]() {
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
	const bool dry = f->dry_mix && f->host.loaded();
	if (dry) {
		for (int c = 0; c < channels; c++)
			if (planes[c])
				f->dry[c].assign(planes[c], planes[c] + audio->frames);
	}
	f->host.process(planes, audio->frames, channels);
	if (dry) {
		for (int c = 0; c < channels; c++)
			if (planes[c] && f->dry[c].size() == audio->frames)
				for (uint32_t i = 0; i < audio->frames; i++)
					planes[c][i] += f->dry[c][i];
	}
	return audio;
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
		text = std::string(obs_module_text("LoadFailed")) + ": " + f->error;
	else if (loaded)
		text = f->host.pluginName() + "  |  " + obs_module_text("Latency") + ": " +
		       std::to_string(f->host.latencySamples()) + " " + obs_module_text("Samples");
	obs_property_set_description(status, text.c_str());
	obs_property_set_visible(status, !text.empty());
}

static bool open_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	if (!f || !f->host.loaded() || f->editor)
		return false;
	const char *name = obs_source_get_name(obs_filter_get_parent(f->source));
	QString title = QString::fromStdString(f->host.pluginName());
	if (name)
		title += QString(" - ") + QString::fromUtf8(name);
	auto *w = new Vst3EditorWindow(f->host.controller(), title);
	if (!w->open()) {
		delete w;
		f->error = obs_module_text("NoEditor");
	} else {
		f->editor = w;
		QObject::connect(w, &Vst3EditorWindow::closed, [f]() { f->editor = nullptr; });
	}
	refresh_buttons(props, f);
	return true;
}

static bool close_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *f = static_cast<vst3_filter *>(data);
	if (f)
		close_editor(f);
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

	obs_properties_add_bool(props, S_DRY_MIX, obs_module_text("DryMix"));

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
	info.save = vst3_save;
	info.filter_audio = vst3_filter_audio;
	info.get_properties = vst3_properties;
	obs_register_source(&info);
	return true;
}

void obs_module_unload(void)
{
	vst3_host_global_free();
}
