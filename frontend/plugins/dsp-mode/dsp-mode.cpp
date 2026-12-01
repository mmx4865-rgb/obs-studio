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
#include <util/config-file.h>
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
#include <QTimer>
#include <QVBoxLayout>

#include <QMessageBox>

#include <atomic>
#include <cmath>
#include <string>

#include "default-device.hpp"
#include "karaoke-setup.hpp"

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
	bool exclusive = false; /* opt-in: some drivers do not handle exclusive streams well */
	std::string bus = "Master";
	/* listening on speakers: only PC sound is played there, never the microphone (a microphone
	 * hears the speakers: howling) */
	bool speakers = false;
	/* optional speakers device: used automatically while the headphones are unplugged */
	std::string speakers_id, speakers_name;
	bool auto_switch = true;
	/* singing stream: the PC sound goes into the stream directly, moved later by sync_ms so the
	 * voice (sung to it as heard) lines up; the bus (headphones) keeps its timing */
	bool karaoke = false;
	int sync_ms = 40;
	/* state, for restoring */
	bool switched = false;
	DefaultDevices saved;
};

static Config cfg;
static obs_hotkey_id toggle_hotkey = OBS_INVALID_HOTKEY_ID;
static std::string last_status;
static bool exclusive_notice = false; /* exclusive mode was turned off after a crash */
/* private source: never saved into a scene collection, never visible in the UI */
static OBSSource pc_src;
static QTimer *guard_timer = nullptr;

/* Speaker mode in effect: chosen in the dialog, or switched to automatically (headphones
 * unplugged) or with the hotkey. */
static bool auto_spk = false;
static bool manual_override = false; /* the hotkey was used: auto-detection waits for a plug change */
static bool spk_mode()
{
	return cfg.speakers || auto_spk;
}
/* the device that is listened to right now */
static const std::string &out_id()
{
	return spk_mode() && !cfg.speakers_id.empty() ? cfg.speakers_id : cfg.phones_id;
}
static const std::string &out_name()
{
	return spk_mode() && !cfg.speakers_id.empty() ? cfg.speakers_name : cfg.phones_name;
}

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
	cfg.exclusive = obs_data_has_user_value(d, "exclusive") ? obs_data_get_bool(d, "exclusive") : false;
	const char *bus = obs_data_get_string(d, "bus");
	cfg.bus = *bus ? bus : "Master";
	cfg.speakers = obs_data_get_bool(d, "speakers");
	cfg.speakers_id = obs_data_get_string(d, "speakers_id");
	cfg.speakers_name = obs_data_get_string(d, "speakers_name");
	cfg.auto_switch = obs_data_has_user_value(d, "auto_switch") ? obs_data_get_bool(d, "auto_switch") : true;
	cfg.karaoke = obs_data_get_bool(d, "karaoke");
	cfg.sync_ms = obs_data_has_user_value(d, "sync_ms") ? (int)obs_data_get_int(d, "sync_ms") : 40;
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
	obs_data_set_bool(d, "speakers", cfg.speakers);
	obs_data_set_string(d, "speakers_id", cfg.speakers_id.c_str());
	obs_data_set_string(d, "speakers_name", cfg.speakers_name.c_str());
	obs_data_set_bool(d, "auto_switch", cfg.auto_switch);
	if (toggle_hotkey != OBS_INVALID_HOTKEY_ID) {
		OBSDataArrayAutoRelease keys = obs_hotkey_save(toggle_hotkey);
		obs_data_set_array(d, "toggle_hotkey", keys);
	}
	obs_data_set_bool(d, "karaoke", cfg.karaoke);
	obs_data_set_int(d, "sync_ms", cfg.sync_ms);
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
	bool ok = restore_default_playback(cfg.saved);
	if (!ok && !cfg.phones_id.empty() && cfg.phones_id != cfg.cable_id) {
		/* a saved device is gone (unplugged): never leave Windows on the cable */
		ok = set_default_playback(cfg.phones_id);
		if (ok)
			blog(LOG_INFO, "[dsp-mode] saved device unavailable, default set to the headphones");
	}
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

/* Earlier versions created a normal (saved) source with this name: remove it from the
 * scene collection, it would otherwise come back on every load and capture the cable twice. */
static void remove_legacy_pc_source()
{
	OBSSourceAutoRelease old = obs_get_source_by_name(PC_SOURCE_NAME);
	if (old && old.Get() != pc_src.Get()) {
		blog(LOG_INFO, "[dsp-mode] removing the old saved '%s' source", PC_SOURCE_NAME);
		obs_source_remove(old);
	}
}

static void howl_check(void *, obs_source_t *source, const struct audio_data *audio, bool muted);

static void ensure_pc_source()
{
	OBSDataAutoRelease s = obs_data_create();
	/* speakers: Windows keeps playing to the speakers; OBS takes the sound from there (loopback),
	 * so the virtual cable stays free (e.g. to send OBS's microphone to Discord) */
	obs_data_set_string(s, "device_id", spk_mode() ? out_id().c_str() : cfg.cable_id.c_str());
	if (!pc_src) {
		OBSSourceAutoRelease created = obs_source_create_private(OUTPUT_CAPTURE_ID, PC_SOURCE_NAME, s);
		if (!created) {
			blog(LOG_WARNING, "[dsp-mode] could not create the PC sound source");
			return;
		}
		pc_src = created.Get();
		obs_source_add_audio_capture_callback(pc_src, howl_check, nullptr);
	} else {
		obs_source_update(pc_src, s);
	}
	obs_source_t *src = pc_src;

	OBSSourceAutoRelease send = obs_source_get_filter_by_name(src, PC_SEND_NAME);
	if (spk_mode()) {
		/* speakers: the PC sound is already heard from the speakers (it is captured from them):
		 * it only goes into the stream mix, never through the bus or the monitoring */
		if (send)
			obs_source_filter_remove(src, send);
		obs_source_set_monitoring_type(src, OBS_MONITORING_TYPE_NONE);
		obs_source_set_sync_offset(src, 0);
		obs_set_output_source(PC_CHANNEL, src);
		return;
	}
	obs_source_set_monitoring_type(src, OBS_MONITORING_TYPE_NONE);
	/* singing stream: also straight into the stream, later by sync_ms (the send to the bus is
	 * taken before the offset, so the headphones are not delayed) */
	obs_source_set_sync_offset(src, cfg.karaoke ? (int64_t)cfg.sync_ms * 1000000 : 0);

	/* send it to the bus (Master) and keep it out of the plain mix: it is heard through the bus */
	OBSDataAutoRelease fs = obs_data_create();
	obs_data_set_string(fs, "bus", cfg.bus.c_str());
	obs_data_set_bool(fs, "send_only", !cfg.karaoke);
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

/* ---- feedback (howling) guard ----------------------------------------------------------
 * Whatever closes the loop (an app playing a microphone into the cable, a laptop's built-in
 * microphone hearing the speakers, an output sent back into the cable...), a howl is a loud,
 * almost pure tone that does not stop. Measured on the PC sound in 50 ms windows: loud
 * (RMS above -15 dBFS), the crest factor of a sine (peak/RMS below 1.8; music is usually
 * above 3) and above 150 Hz, for 1.5 s in a row -> the PC sound is muted at once and the user is told. */
static std::atomic<bool> howl_detected{false};
static std::atomic<bool> howl_reported{false};

struct HowlMeter {
	double sum = 0.0;
	float peak = 0.0f;
	size_t n = 0;
	size_t crossings = 0; /* sign changes: 2 per period, gives the pitch of a pure tone */
	float last = 0.0f;
	int run = 0; /* consecutive windows that look like a howl */
};
static HowlMeter howl_meter; /* audio thread only */

static void howl_check(void *, obs_source_t *source, const struct audio_data *audio, bool muted)
{
	if (muted || !audio || !audio->data[0])
		return;
	const uint32_t rate = audio_output_get_sample_rate(obs_get_audio());
	const size_t window = rate / 20; /* 50 ms */
	const float *l = (const float *)audio->data[0];
	const float *r = audio->data[1] ? (const float *)audio->data[1] : l;
	HowlMeter &m = howl_meter;
	for (uint32_t i = 0; i < audio->frames; i++) {
		const float v = 0.5f * (l[i] + r[i]);
		m.sum += (double)v * v;
		const float a = std::fabs(v);
		if (a > m.peak)
			m.peak = a;
		if ((v < 0.0f) != (m.last < 0.0f))
			m.crossings++;
		m.last = v;
		if (++m.n < window)
			continue;
		const double rms = std::sqrt(m.sum / (double)m.n);
		const double hz = (double)m.crossings * 10.0; /* crossings / 2 per 50 ms */
		/* howling sits in the voice/speaker range; a long pure bass note (below 150 Hz) is music */
		const bool tone = rms > 0.178 /* -15 dBFS */ && m.peak < 1.8 * rms && hz > 150.0;
		m.run = tone ? m.run + 1 : 0;
		m.sum = 0.0;
		m.peak = 0.0f;
		m.n = 0;
		m.crossings = 0;
		if (m.run >= 30 /* 1.5 s */ && !howl_detected.load()) {
			howl_detected = true;
			obs_source_set_muted(source, true); /* break the loop now */
			blog(LOG_WARNING, "[dsp-mode] howling detected in the PC sound: PC sound muted");
		}
	}
}

static void remove_pc_source()
{
	if (pc_src)
		obs_source_remove_audio_capture_callback(pc_src, howl_check, nullptr);
	obs_set_output_source(PC_CHANNEL, nullptr);
	pc_src = nullptr; /* last reference: the capture of the cable stops */
}

/* An "Output to Device" filter that plays into the DSP cable feeds OBS's own sound back into the
 * PC sound: a loop. Such filters are turned off (the user is told which). */
static std::string disable_outputs_into_cable()
{
	if (cfg.cable_id.empty())
		return {};
	struct Ctx {
		std::string names;
		obs_source_t *parent = nullptr;
	} ctx;
	auto check_filters = [](void *param, obs_source_t *src) -> bool {
		auto *c = static_cast<Ctx *>(param);
		c->parent = src;
		obs_source_enum_filters(
			src,
			[](obs_source_t *, obs_source_t *f, void *p) {
				auto *c = static_cast<Ctx *>(p);
				const char *id = obs_source_get_unversioned_id(f);
				if (!id || strcmp(id, "audio_device_output") != 0 || !obs_source_enabled(f))
					return;
				OBSDataAutoRelease fs = obs_source_get_settings(f);
				if (cfg.cable_id != obs_data_get_string(fs, "device_id"))
					return;
				obs_source_set_enabled(f, false);
				blog(LOG_WARNING, "[dsp-mode] '%s' -> '%s' played into the DSP cable: turned off",
				     obs_source_get_name(c->parent), obs_source_get_name(f));
				if (!c->names.empty())
					c->names += ", ";
				c->names += std::string(obs_source_get_name(c->parent)) + " / " + obs_source_get_name(f);
			},
			c);
		return true;
	};
	obs_enum_sources(check_filters, &ctx);
	obs_enum_scenes(check_filters, &ctx);
	return ctx.names;
}

static void show_warning(const char *text)
{
	auto *main = static_cast<QWidget *>(obs_frontend_get_main_window());
	auto *box = new QMessageBox(QMessageBox::Warning, obs_module_text("DspMode"), QString::fromUtf8(text),
				    QMessageBox::Ok, main);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->show(); /* not modal: OBS keeps running */
}

/* Monitoring must never play into the cable (it would be captured again: feedback). A profile
 * switch or Settings -> Audio can set it back to "default", which is the cable now. */
static void check_auto_speakers();

static void guard_monitoring_device()
{
	check_auto_speakers();
	if (howl_detected && !howl_reported) {
		howl_reported = true;
		last_status = obs_module_text("Status.Howl");
		show_warning(obs_module_text("Status.Howl"));
	}
	if (!cfg.enabled || cfg.phones_id.empty())
		return;
	const std::string looped = spk_mode() ? std::string() : disable_outputs_into_cable();
	if (!looped.empty()) {
		std::string t = obs_module_text("Status.OutputIntoCable");
		t += "\n" + looped;
		last_status = t;
		show_warning(t.c_str());
	}
	const char *name = nullptr, *id = nullptr;
	obs_get_audio_monitoring_device(&name, &id);
	if (id && (strcmp(id, "default") == 0 || cfg.cable_id == id)) {
		blog(LOG_INFO, "[dsp-mode] monitoring device was '%s': back to the headphones", id);
		obs_set_audio_monitoring_device(out_name().c_str(), out_id().c_str());
	}
}

/* DSP mode off: monitoring goes back to the device chosen in the profile's settings */
static void restore_profile_monitoring()
{
	config_t *c = obs_frontend_get_profile_config();
	if (!c)
		return;
	const char *name = config_get_string(c, "Audio", "MonitoringDeviceName");
	const char *id = config_get_string(c, "Audio", "MonitoringDeviceId");
	if (name && id && *name && *id)
		obs_set_audio_monitoring_device(name, id);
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
		/* the device the PC sound is taken from: the cable, or the speakers in speaker mode */
		const std::string &pc_dev = spk_mode() ? out_id() : cfg.cable_id;
		if (id && (strcmp(id, "default") == 0 || pc_dev == id) && !obs_source_muted(s))
			return true;
	}
	return false;
}

/* ---- speakers: keep microphones off the monitoring --------------------------------------- */

/* Sources that carry (or may carry) a microphone: audio inputs and bus returns. In speaker mode
 * their monitoring is turned off; the previous setting is saved and put back afterwards. */
static bool may_carry_mic(obs_source_t *s)
{
	const char *id = obs_source_get_unversioned_id(s);
	if (!id)
		return false;
	if (strcmp(id, "audio_bus_return") == 0 || strcmp(id, "wasapi_input_capture") == 0 ||
	    strcmp(id, "pulse_input_capture") == 0 || strcmp(id, "coreaudio_input_capture") == 0 ||
	    strcmp(id, "dshow_input") == 0 || strcmp(id, "asio_input_capture") == 0)
		return true;
	return false;
}

static std::string speaker_saved_file()
{
	char *p = obs_module_config_path("speaker-monitoring.json");
	std::string f = p ? p : "";
	bfree(p);
	return f;
}

static std::string mute_mic_monitoring()
{
	OBSDataAutoRelease saved = obs_data_create_from_json_file_safe(speaker_saved_file().c_str(), "bak");
	if (!saved)
		saved = obs_data_create();
	std::string names;
	std::pair<obs_data_t *, std::string *> ctx(saved.Get(), &names);
	obs_enum_sources(
		[](void *param, obs_source_t *s) {
			auto *ctx = static_cast<std::pair<obs_data_t *, std::string *> *>(param);
			const obs_monitoring_type t = obs_source_get_monitoring_type(s);
			if (t == OBS_MONITORING_TYPE_NONE)
				return true;
			/* microphones (and buses that carry them) must not reach the speakers; anything else
			 * heard on the speakers reaches the stream through the speaker capture, so it is
			 * "monitor only" (otherwise the stream would get it twice) */
			const bool mic = may_carry_mic(s);
			if (!mic && t == OBS_MONITORING_TYPE_MONITOR_ONLY)
				return true;
			const obs_monitoring_type set = mic ? OBS_MONITORING_TYPE_NONE : OBS_MONITORING_TYPE_MONITOR_ONLY;
			const char *name = obs_source_get_name(s);
			OBSDataAutoRelease entry = obs_data_create();
			obs_data_set_int(entry, "was", (long long)t);
			obs_data_set_int(entry, "set", (long long)set);
			obs_data_set_obj(ctx->first, name, entry);
			obs_source_set_monitoring_type(s, set);
			blog(LOG_INFO, "[dsp-mode] speakers: monitoring of '%s' set to %s", name,
			     mic ? "off" : "monitor only");
			if (!ctx->second->empty())
				*ctx->second += ", ";
			*ctx->second += name;
			return true;
		},
		&ctx);
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	obs_data_save_json_safe(saved, speaker_saved_file().c_str(), "tmp", "bak");
	return names;
}

static void restore_mic_monitoring()
{
	OBSDataAutoRelease saved = obs_data_create_from_json_file_safe(speaker_saved_file().c_str(), "bak");
	if (!saved)
		return;
	for (obs_data_item_t *item = obs_data_first(saved); item; obs_data_item_next(&item)) {
		const char *name = obs_data_item_get_name(item);
		OBSSourceAutoRelease s = obs_get_source_by_name(name);
		OBSDataAutoRelease entry = obs_data_item_get_obj(item);
		const obs_monitoring_type was = entry ? (obs_monitoring_type)obs_data_get_int(entry, "was")
						      : (obs_monitoring_type)obs_data_item_get_int(item);
		const obs_monitoring_type set = entry ? (obs_monitoring_type)obs_data_get_int(entry, "set")
						      : OBS_MONITORING_TYPE_NONE;
		/* only if nobody changed it meanwhile */
		if (s && obs_source_get_monitoring_type(s) == set) {
			obs_source_set_monitoring_type(s, was);
			blog(LOG_INFO, "[dsp-mode] monitoring of '%s' restored", name);
		}
	}
	os_unlink(speaker_saved_file().c_str());
}

/* ---- echo cancellation on the microphones while on speakers ------------------------------- */

#define ECHO_FILTER_NAME "DSP 에코 제거"

static bool is_mic_input(obs_source_t *s)
{
	const char *id = obs_source_get_unversioned_id(s);
	return id && strcmp(id, "audio_bus_return") != 0 && may_carry_mic(s);
}

/* Speakers: the microphone hears them, so an echo canceller is put on every microphone (once,
 * then only enabled / disabled). Headphones: it is turned off (it would only cost delay). */
static void set_mic_echo_cancel(bool on)
{
	obs_enum_sources(
		[](void *param, obs_source_t *s) {
			const bool on = *static_cast<bool *>(param);
			if (!is_mic_input(s))
				return true;
			OBSSourceAutoRelease f = obs_source_get_filter_by_name(s, ECHO_FILTER_NAME);
			if (!f && on) {
				OBSDataAutoRelease fs = obs_data_create();
				f = obs_source_create("echo_cancel_filter", ECHO_FILTER_NAME, fs, nullptr);
				if (f)
					obs_source_filter_add(s, f);
			}
			if (f && obs_source_enabled(f) != on) {
				obs_source_set_enabled(f, on);
				blog(LOG_INFO, "[dsp-mode] echo cancellation %s on '%s'", on ? "on" : "off",
				     obs_source_get_name(s));
			}
			return true;
		},
		&on);
}

static void apply();

/* Headphones unplugged -> speakers (and back), checked every 2 s. */
static void check_auto_speakers()
{
	static int tick = 0;
	static int last_plug = -1;
	if (++tick < 4)
		return;
	tick = 0;
	if (!cfg.enabled || cfg.speakers || !cfg.auto_switch || cfg.speakers_id.empty())
		return;
	const bool phones_in = playback_device_active(cfg.phones_id);
	if (last_plug != (int)phones_in) {
		manual_override = false; /* a plug change ends a hotkey choice */
		last_plug = (int)phones_in;
	}
	if (manual_override)
		return;
	const bool want = !phones_in && playback_device_active(cfg.speakers_id);
	if (want != auto_spk) {
		auto_spk = want;
		blog(LOG_INFO, "[dsp-mode] headphones %s: %s mode", phones_in ? "plugged in" : "unplugged",
		     want ? "speaker" : "headphone");
		apply();
	}
}

/* hotkey: switch between headphones and speakers by hand */
static void toggle_speakers()
{
	if (!cfg.enabled || cfg.speakers)
		return;
	auto_spk = !auto_spk;
	manual_override = true;
	blog(LOG_INFO, "[dsp-mode] hotkey: %s mode", auto_spk ? "speaker" : "headphone");
	apply();
}

/* ---- apply ----------------------------------------------------------------------------- */

static void apply()
{
	remove_legacy_pc_source();
	if (!cfg.enabled) {
		const bool was_on = pc_src || obs_get_audio_monitoring_exclusive();
		const bool restored = restore_defaults(true);
		remove_pc_source();
		obs_set_audio_monitoring_exclusive(false);
		restore_mic_monitoring();
		if (was_on)
			restore_profile_monitoring();
		last_status = obs_module_text(restored ? "Status.Off" : "Status.RestoreFailed");
		return;
	}
	if (cfg.phones_id.empty() || (!spk_mode() && cfg.cable_id.empty())) {
		last_status = obs_module_text("Status.ChooseDevices");
		return;
	}
	if (!spk_mode() && cfg.cable_id == cfg.phones_id) {
		last_status = obs_module_text("Status.SameDevice");
		return;
	}
	/* the headphones first, explicitly (never "default": that is the cable now) */
	obs_set_audio_monitoring_device(out_name().c_str(), out_id().c_str());
	/* speakers: Windows plays to them as usual, and the loopback capture of a device needs
	 * shared mode - no exclusive output, no default device switch */
	obs_set_audio_monitoring_exclusive(spk_mode() ? false : cfg.exclusive);
	bool switched = true;
	if (spk_mode())
		restore_defaults(true);
	else
		switched = switch_defaults();
	std::string muted;
	if (spk_mode())
		muted = mute_mic_monitoring();
	else
		restore_mic_monitoring();
	ensure_pc_source();
	/* "Apply" also clears a howl stop: PC sound on again */
	if (pc_src && howl_detected) {
		obs_source_set_muted(pc_src, false);
		howl_detected = false;
		howl_reported = false;
	}
	const std::string looped = spk_mode() ? std::string() : disable_outputs_into_cable();

	last_status = switched ? obs_module_text("Status.On") : obs_module_text("Status.SwitchFailed");
	if (exclusive_notice) {
		last_status += "\n";
		last_status += obs_module_text("Status.ExclusiveOffAfterCrash");
	}
	set_mic_echo_cancel(spk_mode());
	if (spk_mode()) {
		last_status += "\n";
		last_status += obs_module_text(auto_spk && !cfg.speakers ? "Status.AutoSpeakers" : "Status.Speakers");
		if (!muted.empty()) {
			last_status += "\n";
			last_status += obs_module_text("Status.SpeakersMuted");
			last_status += " " + muted;
		}
	}
	if (!looped.empty()) {
		last_status += "\n";
		last_status += obs_module_text("Status.OutputIntoCable");
		last_status += "\n" + looped;
	}
	if (desktop_audio_follows_default()) {
		last_status += "\n";
		last_status += obs_module_text(spk_mode() ? "Status.DesktopAudioWarningSpeakers"
						    : "Status.DesktopAudioWarning");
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
	auto *spkdev = new QComboBox();
	fill_devices(spkdev, devs, cfg.speakers_id);
	form->addRow(obs_module_text("SpeakersDevice"), spkdev);
	auto *autosw = new QCheckBox(obs_module_text("AutoSwitch"));
	autosw->setChecked(cfg.auto_switch);
	autosw->setToolTip(obs_module_text("AutoSwitch.Description"));
	form->addRow(autosw);
	auto *spk = new QCheckBox(obs_module_text("Speakers"));
	spk->setChecked(cfg.speakers);
	spk->setToolTip(obs_module_text("Speakers.Description"));
	form->addRow(spk);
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
		cfg.speakers = spk->isChecked();
		cfg.speakers_id = spkdev->currentData().toString().toStdString();
		cfg.speakers_name = cfg.speakers_id.empty() ? std::string() : spkdev->currentText().toStdString();
		cfg.auto_switch = autosw->isChecked();
		manual_override = false;
		cfg.bus = bus->text().trimmed().isEmpty() ? "Master" : bus->text().trimmed().toStdString();
		save_config();
		apply();
		status->setText(QString::fromStdString(last_status));
	});
	QObject::connect(restoreBtn, &QPushButton::clicked, &dlg, [&]() {
		/* emergency button: also restores if the saved state says nothing was switched */
		if (!cfg.switched && !cfg.saved.console.empty())
			cfg.switched = true;
		const bool ok = restore_defaults();
		cfg.enabled = false;
		enable->setChecked(false);
		save_config();
		apply();
		status->setText(QString::fromStdString(obs_module_text(ok ? "Status.Restored" : "Status.RestoreFailed")));
	});
	QObject::connect(closeBtn, &QPushButton::clicked, &dlg, &QDialog::reject);
	dlg.exec();
}

/* ---- lifetime --------------------------------------------------------------------------- */

static void on_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		if (!guard_timer) {
			guard_timer = new QTimer(static_cast<QObject *>(obs_frontend_get_main_window()));
			QObject::connect(guard_timer, &QTimer::timeout, &guard_monitoring_device);
			guard_timer->start(500);
		}
		apply();
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		apply();
		break;
	case OBS_FRONTEND_EVENT_PROFILE_CHANGED:
		/* the new profile sets its own monitoring device (often "default" = the cable) */
		guard_monitoring_device();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		/* give Windows back its normal default device */
		if (guard_timer) {
			guard_timer->stop();
			guard_timer = nullptr; /* deleted with the main window */
		}
		restore_defaults(true);
		remove_pc_source();
		break;
	default:
		break;
	}
}

static void toggle_speakers();

static void on_toggle_hotkey(void *, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	/* hotkeys come on their own thread: switch on the UI thread */
	auto *main = static_cast<QObject *>(obs_frontend_get_main_window());
	if (main)
		QMetaObject::invokeMethod(main, []() { toggle_speakers(); }, Qt::QueuedConnection);
}

static void register_hotkey()
{
	toggle_hotkey = obs_hotkey_register_frontend("dsp_mode.toggle_speakers", obs_module_text("Hotkey.Toggle"),
						     on_toggle_hotkey, nullptr);
	OBSDataAutoRelease d = obs_data_create_from_json_file_safe(config_file().c_str(), "bak");
	if (d) {
		OBSDataArrayAutoRelease keys = obs_data_get_array(d, "toggle_hotkey");
		if (keys)
			obs_hotkey_load(toggle_hotkey, keys);
	}
}

bool obs_module_load(void)
{
	load_config();
	/* OBS did not exit cleanly last time (the default device is still switched): if exclusive
	 * mode was on, turn it off - some audio drivers do not cope with it */
	if (cfg.switched && cfg.enabled && cfg.exclusive) {
		cfg.exclusive = false;
		save_config();
		blog(LOG_WARNING, "[dsp-mode] OBS did not exit cleanly: exclusive headphones turned off");
		exclusive_notice = true;
	}
	/* restore first (DSP mode switches again later) */
	if (cfg.switched && !cfg.enabled)
		restore_defaults(true);
	obs_frontend_add_tools_menu_item(obs_module_text("DspMode"), open_dialog, nullptr);
	obs_frontend_add_tools_menu_item(obs_module_text("Karaoke"), karaoke_setup_open, nullptr);
	obs_frontend_add_event_callback(on_event, nullptr);
	register_hotkey();
	return true;
}

/* ---- used by "Set up singing stream" ----------------------------------------------------- */

bool dsp_mode_has_devices()
{
	return !cfg.cable_id.empty() && !cfg.phones_id.empty() && cfg.cable_id != cfg.phones_id;
}

std::string dsp_mode_enable_singing(int sync_ms)
{
	cfg.enabled = true;
	cfg.speakers = false; /* singing with headphones */
	cfg.karaoke = true;
	cfg.sync_ms = sync_ms;
	cfg.bus = "Master";
	save_config();
	apply();
	return last_status;
}

void dsp_mode_disable_singing()
{
	if (!cfg.karaoke)
		return;
	cfg.karaoke = false;
	save_config();
	if (cfg.enabled)
		apply();
}

bool dsp_mode_enabled()
{
	return cfg.enabled;
}

void obs_module_unload(void)
{
	restore_defaults(true); /* in case EXIT was not delivered */
}
