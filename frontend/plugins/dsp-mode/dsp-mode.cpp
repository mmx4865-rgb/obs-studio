/******************************************************************************
    DSP mode: while OBS runs, every program's sound goes through OBS.

    On start: remember Windows' default playback device, make a virtual cable the default
    (games, browser, Discord now play into it), capture that cable into a "PC sound" source sent
    to a bus (Master), and play the monitoring (Master) on the real headphones - optionally in
    exclusive mode for the lowest latency. On exit, or when turned off, the default device is
    restored. If OBS did not exit cleanly, the next start restores it first.

    Copyright (C) 2026

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include <obs-module.h>
#include <obs.hpp>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPushButton>
#include <QVBoxLayout>

#include <string>

#include "default-device.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("dsp-mode", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "DSP mode: route every program's sound through OBS while it runs";
}

#define PC_SOURCE_NAME "DSP: PC 소리"
#define PC_SEND_NAME "DSP 보내기"
#define PC_CHANNEL 10 /* output channel not used by the frontend: always active, not saved by it */

#ifdef _WIN32
#define OUTPUT_CAPTURE_ID "wasapi_output_capture"
#else
#define OUTPUT_CAPTURE_ID "pulse_output_capture"
#endif

struct Config {
	bool enabled = false;
	std::string cable_id, cable_name;
	std::string phones_id, phones_name;
	bool exclusive = true;
	std::string bus = "Master";
	/* state, for restoring */
	bool switched = false;
	DefaultDevices saved;
};

static Config cfg;
static std::string last_status;

static std::string config_file()
{
	char *p = obs_module_config_path("dsp-mode.json");
	std::string s = p ? p : "";
	bfree(p);
	return s;
}

static void load_config()
{
	OBSDataAutoRelease d = obs_data_create_from_json_file_safe(config_file().c_str(), "bak");
	if (!d)
		return;
	cfg.enabled = obs_data_get_bool(d, "enabled");
	cfg.cable_id = obs_data_get_string(d, "cable_id");
	cfg.cable_name = obs_data_get_string(d, "cable_name");
	cfg.phones_id = obs_data_get_string(d, "phones_id");
	cfg.phones_name = obs_data_get_string(d, "phones_name");
	cfg.exclusive = obs_data_has_user_value(d, "exclusive") ? obs_data_get_bool(d, "exclusive") : true;
	const char *bus = obs_data_get_string(d, "bus");
	cfg.bus = *bus ? bus : "Master";
	cfg.switched = obs_data_get_bool(d, "switched");
	cfg.saved.console = obs_data_get_string(d, "saved_console");
	cfg.saved.multimedia = obs_data_get_string(d, "saved_multimedia");
	cfg.saved.communications = obs_data_get_string(d, "saved_communications");
}

static void save_config()
{
	OBSDataAutoRelease d = obs_data_create();
	obs_data_set_bool(d, "enabled", cfg.enabled);
	obs_data_set_string(d, "cable_id", cfg.cable_id.c_str());
	obs_data_set_string(d, "cable_name", cfg.cable_name.c_str());
	obs_data_set_string(d, "phones_id", cfg.phones_id.c_str());
	obs_data_set_string(d, "phones_name", cfg.phones_name.c_str());
	obs_data_set_bool(d, "exclusive", cfg.exclusive);
	obs_data_set_string(d, "bus", cfg.bus.c_str());
	obs_data_set_bool(d, "switched", cfg.switched);
	obs_data_set_string(d, "saved_console", cfg.saved.console.c_str());
	obs_data_set_string(d, "saved_multimedia", cfg.saved.multimedia.c_str());
	obs_data_set_string(d, "saved_communications", cfg.saved.communications.c_str());
	const std::string f = config_file();
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	obs_data_save_json_safe(d, f.c_str(), "tmp", "bak");
}

/* ---- default device ------------------------------------------------------------------- */

static bool restore_defaults(bool quiet = false)
{
	if (!cfg.switched)
		return true;
	const bool ok = restore_default_playback(cfg.saved);
	blog(ok ? LOG_INFO : LOG_WARNING, "[dsp-mode] %s the default playback device", ok ? "restored" : "could not restore");
	if (ok) {
		cfg.switched = false;
		save_config();
	} else if (!quiet) {
		last_status = obs_module_text("Status.RestoreFailed");
	}
	return ok;
}

static bool switch_defaults()
{
	if (cfg.cable_id.empty())
		return false;
	if (!cfg.switched) {
		/* remember the user's devices first (and persist that before changing anything,
		 * so a crash can still be undone on the next start) */
		DefaultDevices cur = get_default_playback();
		/* already the cable (or unknown): go back to the headphones, never leave Windows on
		 * the cable after OBS closes - nothing would be audible */
		auto fix = [](std::string &id) {
			if (id.empty() || id == cfg.cable_id)
				id = cfg.phones_id;
		};
		fix(cur.console);
		fix(cur.multimedia);
		fix(cur.communications);
		cfg.saved = cur;
		cfg.switched = true;
		save_config();
	}
	const bool ok = set_default_playback(cfg.cable_id);
	if (!ok) {
		/* nothing changed: nothing to restore later */
		restore_default_playback(cfg.saved);
		cfg.switched = false;
		save_config();
	}
	blog(ok ? LOG_INFO : LOG_WARNING, "[dsp-mode] %s the default playback device to '%s'",
	     ok ? "switched" : "could not switch", cfg.cable_name.c_str());
	return ok;
}

/* ---- the "PC sound" source ------------------------------------------------------------- */

static void ensure_pc_source()
{
	OBSSourceAutoRelease src = obs_get_source_by_name(PC_SOURCE_NAME);
	if (!src) {
		OBSDataAutoRelease s = obs_data_create();
		obs_data_set_string(s, "device_id", cfg.cable_id.c_str());
		src = obs_source_create(OUTPUT_CAPTURE_ID, PC_SOURCE_NAME, s, nullptr);
		if (!src) {
			blog(LOG_WARNING, "[dsp-mode] could not create the PC sound source");
			return;
		}
	} else {
		OBSDataAutoRelease s = obs_data_create();
		obs_data_set_string(s, "device_id", cfg.cable_id.c_str());
		obs_source_update(src, s);
	}

	/* send it to the bus (Master) and keep it out of the plain mix: it is heard through the bus */
	OBSSourceAutoRelease send = obs_source_get_filter_by_name(src, PC_SEND_NAME);
	OBSDataAutoRelease fs = obs_data_create();
	obs_data_set_string(fs, "bus", cfg.bus.c_str());
	obs_data_set_bool(fs, "send_only", true);
	obs_data_set_bool(fs, "post_fader", true);
	if (send) {
		obs_source_update(send, fs);
	} else {
		OBSSourceAutoRelease f = obs_source_create("audio_bus_send", PC_SEND_NAME, fs, nullptr);
		if (f)
			obs_source_filter_add(src, f);
		else
			blog(LOG_WARNING, "[dsp-mode] the Send filter (obs-audio-bus) is not available");
	}
	obs_set_output_source(PC_CHANNEL, src); /* active without being in a scene */
}

static void remove_pc_source()
{
	obs_set_output_source(PC_CHANNEL, nullptr);
}

/* Global "Desktop Audio" set to the default device would capture the cable too (doubled). */
static bool desktop_audio_follows_default()
{
	for (int ch = 1; ch <= 2; ch++) {
		OBSSourceAutoRelease s = obs_get_output_source(ch);
		if (!s)
			continue;
		OBSDataAutoRelease d = obs_source_get_settings(s);
		const char *id = obs_data_get_string(d, "device_id");
		if (id && (strcmp(id, "default") == 0 || cfg.cable_id == id) && !obs_source_muted(s))
			return true;
	}
	return false;
}

/* ---- apply ----------------------------------------------------------------------------- */

static void apply()
{
	if (!cfg.enabled) {
		restore_defaults(true);
		remove_pc_source();
		obs_set_audio_monitoring_exclusive(false);
		last_status = obs_module_text("Status.Off");
		return;
	}
	if (cfg.cable_id.empty() || cfg.phones_id.empty()) {
		last_status = obs_module_text("Status.ChooseDevices");
		return;
	}
	if (cfg.cable_id == cfg.phones_id) {
		last_status = obs_module_text("Status.SameDevice");
		return;
	}
	/* the headphones first, explicitly (never "default": that is the cable now) */
	obs_set_audio_monitoring_device(cfg.phones_name.c_str(), cfg.phones_id.c_str());
	obs_set_audio_monitoring_exclusive(cfg.exclusive);
	const bool switched = switch_defaults();
	ensure_pc_source();

	last_status = switched ? obs_module_text("Status.On") : obs_module_text("Status.SwitchFailed");
	if (desktop_audio_follows_default()) {
		last_status += "\n";
		last_status += obs_module_text("Status.DesktopAudioWarning");
	}
}

/* ---- dialog ----------------------------------------------------------------------------- */

static void fill_devices(QComboBox *box, const std::vector<PlaybackDevice> &devs, const std::string &cur)
{
	box->clear();
	box->addItem(obs_module_text("None"), QString());
	for (auto &d : devs)
		box->addItem(QString::fromStdString(d.name), QString::fromStdString(d.id));
	const int i = box->findData(QString::fromStdString(cur));
	box->setCurrentIndex(i >= 0 ? i : 0);
}

static void open_dialog(void *)
{
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	QDialog dlg(main);
	dlg.setWindowTitle(obs_module_text("DspMode"));
	dlg.setMinimumWidth(520);

	auto *layout = new QVBoxLayout(&dlg);
	auto *intro = new QLabel(obs_module_text("Intro"));
	intro->setWordWrap(true);
	layout->addWidget(intro);
	layout->addSpacing(10);

	auto *form = new QFormLayout();
	auto *enable = new QCheckBox(obs_module_text("Enable"));
	enable->setChecked(cfg.enabled);
	form->addRow(enable);

	const auto devs = list_playback_devices();
	auto *cable = new QComboBox();
	fill_devices(cable, devs, cfg.cable_id);
	form->addRow(obs_module_text("Cable"), cable);
	auto *phones = new QComboBox();
	fill_devices(phones, devs, cfg.phones_id);
	form->addRow(obs_module_text("Phones"), phones);
	auto *excl = new QCheckBox(obs_module_text("Exclusive"));
	excl->setChecked(cfg.exclusive);
	form->addRow(excl);
	auto *bus = new QLineEdit(QString::fromStdString(cfg.bus));
	form->addRow(obs_module_text("Bus"), bus);
	layout->addLayout(form);

	layout->addSpacing(6);
	auto *status = new QLabel(QString::fromStdString(last_status));
	status->setWordWrap(true);
	layout->addWidget(status);
	layout->addSpacing(6);

	auto *buttons = new QDialogButtonBox();
	QPushButton *applyBtn = buttons->addButton(obs_module_text("Apply"), QDialogButtonBox::AcceptRole);
	QPushButton *restoreBtn = buttons->addButton(obs_module_text("Restore"), QDialogButtonBox::ResetRole);
	QPushButton *closeBtn = buttons->addButton(QDialogButtonBox::Close);
	layout->addWidget(buttons);

	QObject::connect(applyBtn, &QPushButton::clicked, &dlg, [&]() {
		cfg.enabled = enable->isChecked();
		cfg.cable_id = cable->currentData().toString().toStdString();
		cfg.cable_name = cable->currentText().toStdString();
		cfg.phones_id = phones->currentData().toString().toStdString();
		cfg.phones_name = phones->currentText().toStdString();
		cfg.exclusive = excl->isChecked();
		cfg.bus = bus->text().trimmed().isEmpty() ? "Master" : bus->text().trimmed().toStdString();
		save_config();
		apply();
		status->setText(QString::fromStdString(last_status));
	});
	QObject::connect(restoreBtn, &QPushButton::clicked, &dlg, [&]() {
		/* emergency button: also restores if the saved state says nothing was switched */
		if (!cfg.switched && !cfg.saved.console.empty())
			cfg.switched = true;
		restore_defaults();
		cfg.enabled = false;
		enable->setChecked(false);
		save_config();
		apply();
		status->setText(QString::fromStdString(obs_module_text("Status.Restored")));
	});
	QObject::connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::reject);
	dlg.exec();
}

/* ---- lifetime --------------------------------------------------------------------------- */

static void on_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		apply();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		/* give Windows back its normal default device */
		restore_defaults(true);
		break;
	default:
		break;
	}
}

bool obs_module_load(void)
{
	load_config();
	/* OBS did not exit cleanly last time: restore first (DSP mode switches again later) */
	if (cfg.switched && !cfg.enabled)
		restore_defaults(true);
	obs_frontend_add_tools_menu_item(obs_module_text("DspMode"), open_dialog, nullptr);
	obs_frontend_add_event_callback(on_event, nullptr);
	return true;
}

void obs_module_unload(void)
{
	restore_defaults(true); /* in case EXIT was not delivered */
}
