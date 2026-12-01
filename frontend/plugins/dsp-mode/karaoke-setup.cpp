/******************************************************************************
    "Set up singing stream": builds, in the current scene, the routing for singing
    over an app's sound (MR) with headphones:

      headphones : Master bus  = MR + microphone        (monitor only, lowest delay)
      stream     : MR and microphone from their own sources, MR moved later by the
                   "MR sync" value, so the voice (sung to the MR as heard, i.e. late
                   by the monitoring delay) and the MR line up in the stream
      Discord    : Master bus -> Output to Device (optional)

    The sync offset only moves the MR in the stream; what is heard is not delayed,
    because monitoring is fed as the audio arrives and the Master bus is fed by the
    sends (before the offset).

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <obs.hpp>
#include <obs-frontend-api.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QMainWindow>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include <string>
#include <vector>

#include "karaoke-setup.hpp"

#define MASTER_BUS "Master"
#define MR_NAME "MR (앱 소리)"
#define SEND_NAME "Master 보내기"
#define DISCORD_FILTER "디스코드로 보내기"
#define APP_CAPTURE_ID "wasapi_process_output_capture"
#define MR_ALL_PC "__dsp__" /* all PC sound through DSP mode */

namespace {

struct Item {
	std::string label, value;
};

/* audio inputs that can be a microphone */
bool is_mic_source(obs_source_t *s)
{
	const char *id = obs_source_get_unversioned_id(s);
	if (!id)
		return false;
	static const char *ids[] = {"wasapi_input_capture", "pulse_input_capture", "coreaudio_input_capture",
				    "dshow_input",          "asio_input_capture",  "alsa_input_capture"};
	for (const char *m : ids)
		if (strcmp(id, m) == 0)
			return true;
	return false;
}

std::vector<Item> list_mics()
{
	std::vector<Item> out;
	obs_enum_sources(
		[](void *p, obs_source_t *s) {
			if (is_mic_source(s)) {
				const char *n = obs_source_get_name(s);
				static_cast<std::vector<Item> *>(p)->push_back({n, n});
			}
			return true;
		},
		&out);
	return out;
}

/* entries of a list property of a source type (window list of the app capture, device list
 * of Output to Device) */
std::vector<Item> list_property(const char *source_id, const char *prop)
{
	std::vector<Item> out;
	obs_properties_t *props = obs_get_source_properties(source_id);
	if (!props)
		return out;
	if (obs_property_t *p = obs_properties_get(props, prop)) {
		const size_t n = obs_property_list_item_count(p);
		for (size_t i = 0; i < n; i++) {
			const char *v = obs_property_list_item_string(p, i);
			if (v && *v)
				out.push_back({obs_property_list_item_name(p, i), v});
		}
	}
	obs_properties_destroy(props);
	return out;
}

void fill(QComboBox *box, const std::vector<Item> &items)
{
	for (auto &it : items)
		box->addItem(QString::fromStdString(it.label), QString::fromStdString(it.value));
}

obs_source_t *find_master_return()
{
	obs_source_t *found = nullptr;
	obs_enum_sources(
		[](void *p, obs_source_t *s) {
			const char *id = obs_source_get_unversioned_id(s);
			if (!id || strcmp(id, "audio_bus_return") != 0)
				return true;
			OBSDataAutoRelease st = obs_source_get_settings(s);
			if (strcmp(obs_data_get_string(st, "bus"), MASTER_BUS) == 0) {
				*static_cast<obs_source_t **>(p) = obs_source_get_ref(s);
				return false;
			}
			return true;
		},
		&found);
	return found;
}

void set_filter(obs_source_t *src, const char *id, const char *name, obs_data_t *settings)
{
	OBSSourceAutoRelease f = obs_source_get_filter_by_name(src, name);
	if (f) {
		obs_source_update(f, settings);
		obs_source_set_enabled(f, true);
		return;
	}
	OBSSourceAutoRelease nf = obs_source_create(id, name, settings, nullptr);
	if (nf)
		obs_source_filter_add(src, nf);
}

void send_to_master(obs_source_t *src)
{
	OBSDataAutoRelease s = obs_data_create();
	obs_data_set_string(s, "bus", MASTER_BUS);
	obs_data_set_double(s, "level_db", 0.0);
	obs_data_set_bool(s, "send_only", false); /* the source also goes to the stream itself */
	obs_data_set_bool(s, "post_fader", true);
	set_filter(src, "audio_bus_send", SEND_NAME, s);
}

void add_to_scene(obs_source_t *src)
{
	OBSSourceAutoRelease cur = obs_frontend_get_current_scene();
	obs_scene_t *scene = obs_scene_from_source(cur);
	if (scene && !obs_scene_find_source(scene, obs_source_get_name(src)))
		obs_scene_add(scene, src);
}

std::string build(const std::string &mic_name, const std::string &window, int sync_ms, const std::string &discord_dev)
{
	std::string report;
	auto line = [&](const char *key, const std::string &extra = std::string()) {
		report += "· ";
		report += obs_module_text(key);
		report += extra;
		report += "\n";
	};

	/* 1. Master bus return: headphones only (and Discord), never the stream */
	OBSSourceAutoRelease master = find_master_return();
	if (!master) {
		OBSDataAutoRelease s = obs_data_create();
		obs_data_set_string(s, "bus", MASTER_BUS);
		master = obs_source_create("audio_bus_return", MASTER_BUS, s, nullptr);
		if (!master)
			return obs_module_text("Karaoke.NoBus");
	}
	add_to_scene(master);
	obs_source_set_monitoring_type(master, OBS_MONITORING_TYPE_MONITOR_ONLY);
	line("Karaoke.Done.Master");

	/* 2. microphone: to the stream directly + to the Master bus; not monitored on its own */
	OBSSourceAutoRelease mic = obs_get_source_by_name(mic_name.c_str());
	if (mic) {
		send_to_master(mic);
		obs_source_set_monitoring_type(mic, OBS_MONITORING_TYPE_NONE);
		line("Karaoke.Done.Mic", " (" + mic_name + ")");
	}

	/* 3a. MR = all PC sound, through DSP mode: Windows plays into the virtual cable, so nothing
	 * is heard directly (no doubling); DSP mode takes it from the cable into Master (headphones)
	 * and into the stream, moved later by the sync value */
	if (window == MR_ALL_PC) {
		OBSSourceAutoRelease old_mr = obs_get_source_by_name(MR_NAME);
		if (old_mr) /* an app capture would get the same sound a second time */
			obs_source_set_muted(old_mr, true);
		dsp_mode_enable_singing(sync_ms);
		line("Karaoke.Done.DSP", " (" + std::to_string(sync_ms) + " ms)");
	}
	/* 3b. MR from one app: to the stream (moved later by the sync value) + to the Master bus */
	else if (!window.empty()) {
		dsp_mode_disable_singing();
		if (dsp_mode_enabled())
			line("Karaoke.Warn.DSPDouble");
		OBSSourceAutoRelease mr = obs_get_source_by_name(MR_NAME);
		OBSDataAutoRelease s = obs_data_create();
		obs_data_set_string(s, "window", window.c_str());
		if (mr) {
			obs_source_update(mr, s);
		} else {
			mr = obs_source_create(APP_CAPTURE_ID, MR_NAME, s, nullptr);
		}
		if (mr) {
			add_to_scene(mr);
			send_to_master(mr);
			obs_source_set_monitoring_type(mr, OBS_MONITORING_TYPE_NONE);
			obs_source_set_sync_offset(mr, (int64_t)sync_ms * 1000000);
			line("Karaoke.Done.MR", " (" + std::to_string(sync_ms) + " ms)");
		}
	}

	/* 4. Discord: what is heard (MR + voice) goes to a virtual cable */
	if (!discord_dev.empty()) {
		OBSDataAutoRelease s = obs_data_create();
		obs_data_set_string(s, "device_id", discord_dev.c_str());
		set_filter(master, "audio_device_output", DISCORD_FILTER, s);
		line("Karaoke.Done.Discord");
	}

	blog(LOG_INFO, "[singing setup] mic '%s', app '%s', MR sync %d ms, discord '%s'", mic_name.c_str(),
	     window.c_str(), sync_ms, discord_dev.c_str());
	report += "\n";
	report += obs_module_text(window == MR_ALL_PC ? "Karaoke.AfterSetupDSP" : "Karaoke.AfterSetup");
	return report;
}

} // namespace

void karaoke_setup_open(void *)
{
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	QDialog dlg(main);
	dlg.setWindowTitle(obs_module_text("Karaoke"));
	dlg.setMinimumWidth(560);

	auto *layout = new QVBoxLayout(&dlg);
	auto *intro = new QLabel(obs_module_text("Karaoke.Intro"));
	intro->setWordWrap(true);
	layout->addWidget(intro);
	layout->addSpacing(8);

	auto *form = new QFormLayout();
	auto *mic = new QComboBox();
	fill(mic, list_mics());
	form->addRow(obs_module_text("Karaoke.Mic"), mic);

	auto *app = new QComboBox();
	app->addItem(obs_module_text("Karaoke.AllPC"), QString(MR_ALL_PC));
	app->addItem(obs_module_text("Karaoke.NoApp"), QString());
	fill(app, list_property(APP_CAPTURE_ID, "window"));
	form->addRow(obs_module_text("Karaoke.App"), app);

	auto *sync = new QSpinBox();
	sync->setRange(0, 300);
	sync->setValue(40);
	sync->setSuffix(" ms");
	sync->setToolTip(obs_module_text("Karaoke.Sync.Description"));
	form->addRow(obs_module_text("Karaoke.Sync"), sync);

	auto *discord = new QComboBox();
	discord->addItem(obs_module_text("Karaoke.NoDiscord"), QString());
	fill(discord, list_property("audio_device_output", "device_id"));
	form->addRow(obs_module_text("Karaoke.Discord"), discord);
	layout->addLayout(form);

	auto *syncHelp = new QLabel(obs_module_text("Karaoke.Sync.Description"));
	syncHelp->setWordWrap(true);
	layout->addWidget(syncHelp);
	layout->addSpacing(6);

	auto *status = new QLabel();
	status->setWordWrap(true);
	layout->addWidget(status);

	auto *buttons = new QDialogButtonBox();
	QPushButton *make = buttons->addButton(obs_module_text("Karaoke.Build"), QDialogButtonBox::AcceptRole);
	QPushButton *close = buttons->addButton(QDialogButtonBox::Close);
	layout->addWidget(buttons);

	if (mic->count() == 0) {
		status->setText(obs_module_text("Karaoke.NoMic"));
		make->setEnabled(false);
	}

	QObject::connect(make, &QPushButton::clicked, &dlg, [&]() {
		if (app->currentData().toString() == MR_ALL_PC && !dsp_mode_has_devices()) {
			status->setText(obs_module_text("Karaoke.NeedDSPDevices"));
			return;
		}
		const std::string r = build(mic->currentData().toString().toStdString(),
					    app->currentData().toString().toStdString(), sync->value(),
					    discord->currentData().toString().toStdString());
		status->setText(QString::fromStdString(r));
	});
	QObject::connect(close, &QPushButton::clicked, &dlg, &QDialog::reject);
	dlg.exec();
}
