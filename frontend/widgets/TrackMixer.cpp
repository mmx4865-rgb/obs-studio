/******************************************************************************
    StudioPulse (DAW): track colour, insert FX slots, ROUTE window, bus tracks.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "TrackMixer.hpp"
#include "ConsoleWidgets.hpp"
#include "OBSBasic.hpp"

#include <dialogs/OBSBasicFilters.hpp>
#include <qt-wrappers.hpp>
#ifdef _WIN32
#include <utility/platform.hpp>
#endif

#include <algorithm>

#include <QAbstractButton>
#include <QCheckBox>
#include <QPainter>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFontMetrics>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSlider>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include "moc_TrackMixer.cpp"

/* settings of the "send to input device" filter (plugins/obs-audio-bus) */
static const char *SEND_ID = "audio_bus_send";
static const char *RETURN_ID = "audio_bus_return";
#define S_KIND "target_kind" /* 1 = OBS source, 2 = Windows device */
#define S_TARGET "target"
#define S_TARGET_NAME "target_name"
#define S_DEVICE_NAME "device_name"
#define S_BUS "bus"
#define S_LEVEL "level_db"
#define S_SEND_ONLY "send_only"
#define S_POST_FADER "post_fader"

namespace Track {

QColor Color(obs_source_t *source)
{
	if (!source)
		return QColor();
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	const char *c = obs_data_get_string(priv, "track_color");
	return (c && *c) ? QColor(QString::fromUtf8(c)) : QColor();
}

void SetColor(obs_source_t *source, const QColor &color)
{
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	if (color.isValid())
		obs_data_set_string(priv, "track_color", QT_TO_UTF8(color.name()));
	else
		obs_data_erase(priv, "track_color");
}

const std::vector<QColor> &Palette()
{
	static const std::vector<QColor> p = {
		QColor("#c8463a"), QColor("#d9783a"), QColor("#d9b13a"), QColor("#93ad3c"),
		QColor("#3f9e5a"), QColor("#2f9c94"), QColor("#3a86c8"), QColor("#5d63c9"),
		QColor("#8f52b8"), QColor("#c24a85"), QColor("#8a8f94"), QColor("#a07a55"),
	};
	return p;
}

bool IsSend(obs_source_t *filter)
{
	const char *id = filter ? obs_source_get_unversioned_id(filter) : nullptr;
	return id && strcmp(id, SEND_ID) == 0;
}

static std::vector<OBSSource> filters_of(obs_source_t *source, bool sends)
{
	struct Ctx {
		std::vector<OBSSource> out;
		bool sends;
	} ctx{{}, sends};
	if (!source)
		return {};
	obs_source_enum_filters(
		source,
		[](obs_source_t *, obs_source_t *f, void *param) {
			auto *c = static_cast<Ctx *>(param);
			if (IsSend(f) != c->sends)
				return;
			if (!c->sends && !(obs_source_get_output_flags(f) & OBS_SOURCE_AUDIO))
				return; /* video filters of a media source are not track FX */
			c->out.emplace_back(f);
		},
		&ctx);
	return ctx.out;
}

std::vector<OBSSource> FxFilters(obs_source_t *source)
{
	return filters_of(source, false);
}

std::vector<OBSSource> Sends(obs_source_t *source)
{
	return filters_of(source, true);
}

/* all filters, in chain order (the order they process and the filters window shows) */
static std::vector<OBSSource> chain_of(obs_source_t *source)
{
	std::vector<OBSSource> out;
	obs_source_enum_filters(
		source,
		[](obs_source_t *, obs_source_t *f, void *param) {
			static_cast<std::vector<OBSSource> *>(param)->emplace_back(f);
		},
		&out);
	return out;
}

static bool is_audio_fx(obs_source_t *f)
{
	return !IsSend(f) && (obs_source_get_output_flags(f) & OBS_SOURCE_AUDIO);
}

/* libobs keeps the filters newest-first: array index = count - 1 - chain position */
static void move_to_chain_pos(obs_source_t *source, obs_source_t *filter, size_t count, size_t pos)
{
	obs_source_filter_set_index(source, filter, count - 1 - pos);
}

void PlaceBeforeSends(obs_source_t *source, obs_source_t *filter)
{
	if (!source || !filter || !is_audio_fx(filter))
		return;
	const std::vector<OBSSource> chain = chain_of(source);
	size_t p = 0;
	while (p < chain.size() && chain[p].Get() != filter)
		p++;
	if (p == chain.size())
		return;
	size_t q = p;
	bool over_send = false;
	/* step over the sends right above it (video filters of a media source do not count) */
	while (q > 0 && (IsSend(chain[q - 1]) || !(obs_source_get_output_flags(chain[q - 1]) & OBS_SOURCE_AUDIO))) {
		over_send = over_send || IsSend(chain[q - 1]);
		q--;
	}
	if (!over_send)
		return;
	/* land in front of the first of those sends (video filters above it stay where they are) */
	while (q < p && !IsSend(chain[q]))
		q++;
	move_to_chain_pos(source, filter, chain.size(), q);
	blog(LOG_INFO, "[track] '%s': '%s' placed before the sends", obs_source_get_name(source),
	     obs_source_get_name(filter));
}

static bool is_bridge(obs_source_t *f)
{
	const char *id = obs_source_get_unversioned_id(f);
	if (!id || strcmp(id, "vst3_filter") != 0)
		return false;
	OBSDataAutoRelease st = obs_source_get_settings(f);
	return obs_data_get_bool(st, "dry_mix");
}

void RepairSendOrder(obs_source_t *source, bool allSends)
{
	if (!source)
		return;
	std::vector<OBSSource> todo;
	{
		const std::vector<OBSSource> chain = chain_of(source);
		for (size_t i = 0; i < chain.size(); i++) {
			if (!IsSend(chain[i]))
				continue;
			OBSDataAutoRelease st = obs_source_get_settings(chain[i]);
			if (!allSends && !obs_data_get_bool(st, S_SEND_ONLY))
				continue;
			bool fx_after = false, bridge = false;
			for (size_t j = i + 1; j < chain.size(); j++) {
				if (is_audio_fx(chain[j])) {
					fx_after = true;
					bridge = bridge || is_bridge(chain[j]);
				}
			}
			if (fx_after && !bridge)
				todo.push_back(chain[i]);
		}
	}
	/* in chain order, each to the end: they keep their order among themselves */
	for (OBSSource &f : todo) {
		const std::vector<OBSSource> chain = chain_of(source);
		move_to_chain_pos(source, f, chain.size(), chain.size() - 1);
		blog(LOG_INFO, "[track] '%s': send '%s' moved after the FX",
		     obs_source_get_name(source), obs_source_get_name(f));
	}
}

void RepairSendOrderAll()
{
	std::vector<OBSSource> all;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			if (obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO)
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(src);
			return true;
		},
		&all);
	/* once per collection, remembered on its MASTER bus */
	OBSSource master = EnsureMaster();
	OBSDataAutoRelease priv = master ? obs_source_get_private_settings(master) : nullptr;
	const bool migrate = priv && !obs_data_get_bool(priv, "sends_post_fx");
	for (OBSSource &s : all) /* outside the enumeration: moving filters signals the UI */
		RepairSendOrder(s, migrate);
	if (migrate) {
		obs_data_set_bool(priv, "sends_post_fx", true);
		blog(LOG_INFO, "[track] sends placed after the FX (once for this scene collection)");
	}
}

OBSSource SendTarget(obs_source_t *send)
{
	OBSDataAutoRelease st = obs_source_get_settings(send);
	if (obs_data_get_int(st, S_KIND) != 1)
		return OBSSource();
	const char *uuid = obs_data_get_string(st, S_TARGET);
	if (!uuid || !*uuid)
		return OBSSource();
	OBSSourceAutoRelease t = obs_get_source_by_uuid(uuid);
	return OBSSource(t.Get());
}

QString SendTargetName(obs_source_t *send)
{
	OBSDataAutoRelease st = obs_source_get_settings(send);
	QString n;
	if (obs_data_get_int(st, S_KIND) == 2)
		n = QT_UTF8(obs_data_get_string(st, S_DEVICE_NAME));
	else if (OBSSource t = SendTarget(send))
		n = QT_UTF8(obs_source_get_name(t));
	else
		n = QT_UTF8(obs_data_get_string(st, S_TARGET_NAME));
	if (n.trimmed().isEmpty())
		n = QT_UTF8(obs_data_get_string(st, S_BUS));
	return n.trimmed().isEmpty() ? QTStr("VolControl.BusSend.NoBus") : n.trimmed();
}

OBSSource FolderParent(obs_source_t *source)
{
	for (OBSSource &s : Sends(source)) {
		/* a disabled send neither blocks nor forwards: the track is heard on its own */
		if (!obs_source_enabled(s))
			continue;
		OBSDataAutoRelease st = obs_source_get_settings(s);
		if (!obs_data_get_bool(st, S_SEND_ONLY))
			continue;
		OBSSource t = SendTarget(s);
		if (t && t.Get() != source && !IsMaster(t)) /* MASTER is not a folder */
			return t;
	}
	return OBSSource();
}

bool Collapsed(obs_source_t *bus)
{
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	return obs_data_get_bool(priv, "track_folder_collapsed");
}

void SetCollapsed(obs_source_t *bus, bool collapsed)
{
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	obs_data_set_bool(priv, "track_folder_collapsed", collapsed);
}

static QString unique_filter_name(obs_source_t *source, const QString &base)
{
	QString name = base;
	for (int i = 2;; i++) {
		OBSSourceAutoRelease f = obs_source_get_filter_by_name(source, QT_TO_UTF8(name));
		if (!f)
			return name;
		name = QString("%1 %2").arg(base).arg(i);
	}
}

static OBSSource add_send(obs_source_t *source, obs_source_t *target, bool sendOnly)
{
	OBSDataAutoRelease st = obs_data_create();
	obs_data_set_int(st, S_KIND, 1);
	obs_data_set_string(st, S_TARGET, obs_source_get_uuid(target));
	obs_data_set_string(st, S_TARGET_NAME, obs_source_get_name(target));
	obs_data_set_double(st, S_LEVEL, 0.0);
	obs_data_set_bool(st, S_SEND_ONLY, sendOnly);
	obs_data_set_bool(st, S_POST_FADER, true);
	const QString name =
		unique_filter_name(source, QString::fromUtf8("→ ") + QT_UTF8(obs_source_get_name(target)));
	OBSSourceAutoRelease f = obs_source_create(SEND_ID, QT_TO_UTF8(name), st, nullptr);
	if (!f)
		return OBSSource();
	obs_source_filter_add(source, f);
	blog(LOG_INFO, "[track] '%s' sends to '%s'%s", obs_source_get_name(source), obs_source_get_name(target),
	     sendOnly ? " (bus)" : "");
	return OBSSource(f.Get());
}

/* does `from` reach `to` through sends (directly or through other tracks)? */
static bool reaches(obs_source_t *from, obs_source_t *to, std::set<obs_source_t *> &seen)
{
	if (from == to)
		return true;
	if (!seen.insert(from).second)
		return false;
	for (OBSSource &f : Sends(from)) {
		OBSSource t = SendTarget(f);
		if (t && reaches(t, to, seen))
			return true;
	}
	return false;
}

bool CanGoInto(obs_source_t *source, obs_source_t *bus)
{
	if (!source || !bus || source == bus)
		return false;
	std::set<obs_source_t *> seen;
	return !reaches(bus, source, seen); /* the bus already sends into this track: a loop */
}

bool PutIntoBus(obs_source_t *source, obs_source_t *bus)
{
	if (!CanGoInto(source, bus)) {
		blog(LOG_WARNING, "[track] '%s' cannot go into '%s': that track sends into it",
		     source ? obs_source_get_name(source) : "", bus ? obs_source_get_name(bus) : "");
		return false;
	}
	bool done = false;
	for (OBSSource &s : Sends(source)) {
		OBSSource t = SendTarget(s);
		OBSDataAutoRelease st = obs_source_get_settings(s);
		const bool only = obs_data_get_bool(st, S_SEND_ONLY);
		if (t.Get() == bus) {
			obs_data_set_bool(st, S_SEND_ONLY, true);
			obs_source_update(s, st);
			obs_source_set_enabled(s, true);
			done = true;
		} else if (only && t) {
			/* one bus at a time: leave the earlier bus (its send goes) */
			obs_source_filter_remove(source, s);
		}
	}
	if (!done)
		add_send(source, bus, true);
	if (OBSBasic *main = OBSBasic::Get())
		main->SaveProject();
	return true;
}

void RemoveFromBus(obs_source_t *source)
{
	/* every "send only" send into a track (ROUTE can tick several): otherwise the track would
	 * just jump into the next bus. Device sends and normal sends stay. */
	if (!FolderParent(source))
		return;
	for (OBSSource &s : Sends(source)) {
		OBSDataAutoRelease st = obs_source_get_settings(s);
		OBSSource t = SendTarget(s);
		if (obs_data_get_bool(st, S_SEND_ONLY) && t && t.Get() != source && !IsMaster(t))
			obs_source_filter_remove(source, s);
	}
	if (OBSBasic *main = OBSBasic::Get())
		main->SaveProject();
}

OBSSource CreateBusTrack(const QString &name)
{
	OBSBasic *main = OBSBasic::Get();
	OBSScene scene = main ? main->GetCurrentScene() : OBSScene();
	/* studio mode: the current scene is the preview. A track put into a bus there would leave the
	 * stream (its send silences it) while the bus is not on air yet: use the program scene. */
	if (main && main->IsPreviewProgramMode()) {
		OBSSource program = main->GetProgramSource();
		if (obs_scene_t *ps = obs_scene_from_source(program))
			scene = ps;
	}
	if (!scene)
		return OBSSource();
	QString n = name;
	for (int i = 2;; i++) {
		OBSSourceAutoRelease existing = obs_get_source_by_name(QT_TO_UTF8(n));
		if (!existing)
			break;
		n = QString("%1 %2").arg(name).arg(i);
	}
	OBSDataAutoRelease st = obs_data_create();
	obs_data_set_string(st, S_BUS, QT_TO_UTF8(n));
	OBSSourceAutoRelease src = obs_source_create(RETURN_ID, QT_TO_UTF8(n), st, nullptr);
	if (!src)
		return OBSSource();
	obs_scene_add(scene, src);
	blog(LOG_INFO, "[track] created bus track '%s'", QT_TO_UTF8(n));
	main->SaveProject();
	return OBSSource(src.Get());
}

/* ---- MASTER bus ---- */

#define P_MASTER "studiopulse_master"
#define MASTER_BUS_NAME "StudioPulse MASTER"

bool IsMaster(obs_source_t *source)
{
	if (!source)
		return false;
	const char *id = obs_source_get_unversioned_id(source);
	if (!id || strcmp(id, RETURN_ID) != 0)
		return false;
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	return obs_data_get_bool(priv, P_MASTER);
}

OBSSource Master()
{
	OBSSourceAutoRelease ch = obs_get_output_source(kMasterChannel);
	if (IsMaster(ch))
		return OBSSource(ch.Get());
	OBSSource found;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			/* a removed one may still be alive (a window holding it) while another scene
			 * collection loads: never pick that */
			if (!IsMaster(src) || obs_source_removed(src))
				return true;
			*static_cast<OBSSource *>(param) = src;
			return false;
		},
		&found);
	return found;
}

OBSSource EnsureMaster()
{
	OBSSource m = Master();
	if (!m) {
		QString name = "MASTER";
		for (int i = 2;; i++) {
			OBSSourceAutoRelease existing = obs_get_source_by_name(QT_TO_UTF8(name));
			if (!existing)
				break;
			name = QString("MASTER %1").arg(i);
		}
		OBSDataAutoRelease st = obs_data_create();
		obs_data_set_string(st, S_BUS, MASTER_BUS_NAME);
		OBSSourceAutoRelease src = obs_source_create(RETURN_ID, QT_TO_UTF8(name), st, nullptr);
		if (!src)
			return OBSSource();
		OBSDataAutoRelease priv = obs_source_get_private_settings(src);
		obs_data_set_bool(priv, P_MASTER, true);
		blog(LOG_INFO, "[track] created the MASTER bus '%s'", QT_TO_UTF8(name));
		m = src.Get();
	}
	OBSSourceAutoRelease ch = obs_get_output_source(kMasterChannel);
	if (ch.Get() != m.Get()) {
		if (ch)
			blog(LOG_WARNING, "[track] output channel %u held '%s': MASTER takes it", kMasterChannel,
			     obs_source_get_name(ch));
		obs_set_output_source(kMasterChannel, m);
	}
	return m;
}

bool MasterSend(obs_source_t *source)
{
	for (OBSSource &s : Sends(source)) {
		if (!obs_source_enabled(s))
			continue;
		OBSDataAutoRelease st = obs_source_get_settings(s);
		if (obs_data_get_bool(st, S_SEND_ONLY) && IsMaster(SendTarget(s)))
			return true;
	}
	return false;
}

bool SetMasterSend(obs_source_t *source, bool on)
{
	if (!source || IsMaster(source))
		return false;
	if (on && FolderParent(source))
		return false; /* in a bus: the bus track's own Master send decides */
	OBSSource master = on ? EnsureMaster() : Master();
	if (!master)
		return !on;
	if (on) { /* MASTER (its FX) sending to this track: that would be a loop, the plug-in refuses
		   * it and the send-only send would silence the track */
		std::set<obs_source_t *> seen;
		if (reaches(master, source, seen))
			return false;
	}
	bool have = false;
	for (OBSSource &s : Sends(source)) {
		if (SendTarget(s).Get() != master.Get())
			continue;
		if (on && !have) {
			OBSDataAutoRelease st = obs_source_get_settings(s);
			obs_data_set_bool(st, S_SEND_ONLY, true);
			obs_source_update(s, st);
			obs_source_set_enabled(s, true);
			have = true;
		} else {
			obs_source_filter_remove(source, s); /* off, or a second send to MASTER */
		}
	}
	if (on && !have)
		add_send(source, master, true);
	blog(LOG_INFO, "[track] '%s' Master send %s", obs_source_get_name(source), on ? "on" : "off");
	if (OBSBasic *main = OBSBasic::Get())
		main->SaveProject();
	return true;
}

/* ---- headphones = MASTER ---- */

#define P_MON_PREV "monitor_master_mode_prev" /* monitoring type before the mode turned it on */

void ApplyMonitorMasterMode(bool on)
{
	obs_set_monitor_master_only(on);
	std::vector<OBSSource> all;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			const char *id = obs_source_get_unversioned_id(src);
			if (id && strcmp(id, RETURN_ID) == 0)
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(src);
			return true;
		},
		&all);
	if (OBSSource m = Master(); m && std::find(all.begin(), all.end(), m) == all.end())
		all.push_back(m);
	for (OBSSource &s : all) {
		OBSDataAutoRelease priv = obs_source_get_private_settings(s);
		const bool changed = obs_data_has_user_value(priv, P_MON_PREV);
		/* goes straight out: not into another bus, and not to MASTER */
		const bool endpoint = IsMaster(s) || (!FolderParent(s) && !MasterSend(s));
		if (on && endpoint) {
			if (obs_source_get_monitoring_type(s) == OBS_MONITORING_TYPE_NONE && !changed) {
				obs_data_set_int(priv, P_MON_PREV, OBS_MONITORING_TYPE_NONE);
				obs_source_set_monitoring_type(s, OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
				blog(LOG_INFO, "[track] headphones = MASTER: monitoring '%s'", obs_source_get_name(s));
			}
		} else if (changed) {
			/* mode off, or no longer an endpoint (it now goes into a bus): put it back, unless
			 * the user has set it to something else since */
			if (obs_source_get_monitoring_type(s) == OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT)
				obs_source_set_monitoring_type(s,
							       (obs_monitoring_type)obs_data_get_int(priv, P_MON_PREV));
			obs_data_erase(priv, P_MON_PREV);
		}
	}
}

void SetMonitorMasterMode(bool on)
{
	/* routing changes (a new bus, a Master send switched): keep the buses that go straight out
	 * monitored while the mode is on */
	static QPointer<QTimer> keep;
	if (!keep) {
		keep = new QTimer(qApp);
		keep->setInterval(2000);
		QObject::connect(keep, &QTimer::timeout, [] { ApplyMonitorMasterMode(true); });
	}
	ApplyMonitorMasterMode(on);
	if (on)
		keep->start();
	else
		keep->stop();
	if (config_t *cfg = App()->GetUserConfig()) {
		if (config_get_bool(cfg, "StudioPulse", "MonitorMasterOnly") != on) {
			config_set_bool(cfg, "StudioPulse", "MonitorMasterOnly", on);
			config_save_safe(cfg, "tmp", nullptr);
		}
	}
	emit ConsoleBus::Get()->MonitorMasterChanged(on);
}

/* ---- bus FX bypass ---- */

#define P_BYPASS "fx_bypass"
#define P_BYPASS_LIST "fx_bypass_list"
#define P_BYPASS_CHILDREN "fx_bypass_children"
#define P_BYPASS_OWNER "fx_bypass_owner" /* uuid of the bus that made the record */

bool IsBus(obs_source_t *source)
{
	if (!source)
		return false;
	const char *id = obs_source_get_unversioned_id(source);
	return id && strcmp(id, RETURN_ID) == 0 && !IsMaster(source);
}

/* the bus and every track in it, nested buses included */
static std::vector<OBSSource> folder_tree(obs_source_t *bus)
{
	std::vector<OBSSource> all;
	obs_enum_sources(
		[](void *param, obs_source_t *src) {
			if (obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO)
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(src);
			return true;
		},
		&all);
	std::vector<OBSSource> out{OBSSource(bus)};
	std::set<obs_source_t *> in{bus};
	/* outside the enumeration: FolderParent reads filters and settings */
	for (bool grew = true; grew;) {
		grew = false;
		for (OBSSource &s : all) {
			if (in.count(s))
				continue;
			OBSSource parent = FolderParent(s);
			if (parent && in.count(parent)) {
				in.insert(s);
				out.push_back(s);
				grew = true;
			}
		}
	}
	return out;
}

bool FxBypassed(obs_source_t *bus)
{
	if (!bus)
		return false;
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	return obs_data_get_bool(priv, P_BYPASS);
}

int FxBypassedCount(obs_source_t *bus)
{
	if (!bus)
		return 0;
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	OBSDataArrayAutoRelease list = obs_data_get_array(priv, P_BYPASS_LIST);
	return list ? (int)obs_data_array_count(list) : 0;
}

bool FxBypassChildren(obs_source_t *bus)
{
	if (!bus)
		return false;
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	return obs_data_get_bool(priv, P_BYPASS_CHILDREN);
}

static OBSSource filter_by_uuid(obs_source_t *parent, const char *uuid)
{
	struct Find {
		const char *uuid;
		OBSSource found;
	} find{uuid, OBSSource()};
	obs_source_enum_filters(
		parent,
		[](obs_source_t *, obs_source_t *f, void *param) {
			auto *fd = static_cast<Find *>(param);
			const char *u = obs_source_get_uuid(f);
			if (!fd->found && u && strcmp(u, fd->uuid) == 0)
				fd->found = f;
		},
		&find);
	return find.found;
}

static void set_fx_bypass(obs_source_t *bus, bool on, bool withChildren, bool save);

/* a bypassed bus removed: its tracks' FX must not stay off with nobody to turn them back on */
static void bus_removed(void *removed, calldata_t *cd)
{
	obs_source_t *src = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
	if (!IsBus(src) || !FxBypassed(src))
		return;
	/* the whole collection is being cleared (closing, switching, loading): the bypass stays
	 * saved as it is */
	OBSBasic *main = OBSBasic::Get();
	if (!main || main->SavingDisabled())
		return;
	if (removed && QThread::currentThread() != main->thread()) {
		/* removed by a script / websocket: the UI may read the bus's settings right now, so
		 * restore on the UI thread (the reference keeps the bus alive until then) */
		OBSSourceAutoRelease ref = obs_source_get_ref(src);
		if (!ref)
			return;
		OBSSource keep(ref.Get());
		QTimer::singleShot(0, main, [main, keep] {
			if (main->SavingDisabled())
				return;
			set_fx_bypass(keep, false, false, false);
			main->SaveProject();
		});
		return;
	}
	/* source_destroy runs on libobs' destroy thread, when nothing else can reach the bus */
	set_fx_bypass(src, false, false, false);
	QTimer::singleShot(0, main, [main] { main->SaveProject(); });
}

void CheckFxBypass(obs_source_t *bus)
{
	if (!IsBus(bus) || !FxBypassed(bus))
		return;
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	OBSDataArrayAutoRelease list = obs_data_get_array(priv, P_BYPASS_LIST);
	const size_t n = list ? obs_data_array_count(list) : 0;
	const char *owner = obs_data_get_string(priv, P_BYPASS_OWNER);
	const char *self = obs_source_get_uuid(bus);
	if (*owner && self && strcmp(owner, self) != 0) {
		/* a copy of a bypassed bus (paste / duplicate): the record names the original's FX.
		 * The copy is not bypassed: turn its own copied FX back on (matched by name) */
		int restored = 0;
		for (size_t i = 0; i < n; i++) {
			OBSDataAutoRelease item = obs_data_array_item(list, i);
			if (strcmp(obs_data_get_string(item, "src"), owner) != 0)
				continue; /* the original's tracks: not the copy's business */
			/* the name stored with the record; records from before it: the original's FX */
			std::string fxName = obs_data_get_string(item, "name");
			if (fxName.empty()) {
				OBSSourceAutoRelease orig = obs_get_source_by_uuid(owner);
				OBSSource of = orig ? filter_by_uuid(orig, obs_data_get_string(item, "fx"))
						    : OBSSource();
				if (of)
					fxName = obs_source_get_name(of);
			}
			if (fxName.empty())
				continue;
			OBSSourceAutoRelease mine = obs_source_get_filter_by_name(bus, fxName.c_str());
			if (mine && !obs_source_enabled(mine)) {
				obs_source_set_enabled(mine, true);
				restored++;
			}
		}
		obs_data_erase(priv, P_BYPASS_LIST);
		obs_data_erase(priv, P_BYPASS_CHILDREN);
		obs_data_erase(priv, P_BYPASS_OWNER);
		obs_data_set_bool(priv, P_BYPASS, false);
		blog(LOG_INFO, "[track] '%s' is a copy of a bypassed bus: not bypassed, %d FX back on",
		     obs_source_get_name(bus), restored);
		return;
	}
	if (!n)
		return;
	/* drop entries whose FX is on again (turned on by hand, or the bus came back by undo after
	 * its deletion turned them on): ending the bypass must not touch them */
	OBSDataArrayAutoRelease kept = obs_data_array_create();
	for (size_t i = 0; i < n; i++) {
		OBSDataAutoRelease item = obs_data_array_item(list, i);
		OBSSourceAutoRelease t = obs_get_source_by_uuid(obs_data_get_string(item, "src"));
		OBSSource f = t ? filter_by_uuid(t, obs_data_get_string(item, "fx")) : OBSSource();
		if (f && !obs_source_enabled(f))
			obs_data_array_push_back(kept, item);
	}
	const size_t left = obs_data_array_count(kept);
	if (left == n)
		return;
	if (left) {
		obs_data_set_array(priv, P_BYPASS_LIST, kept);
		return;
	}
	obs_data_erase(priv, P_BYPASS_LIST);
	obs_data_erase(priv, P_BYPASS_CHILDREN);
	obs_data_erase(priv, P_BYPASS_OWNER);
	obs_data_set_bool(priv, P_BYPASS, false);
	blog(LOG_INFO, "[track] FX bypass of bus '%s' ended: its FX are all on again", obs_source_get_name(bus));
}

void WatchBypassedBuses()
{
	static bool connected = false;
	if (connected)
		return;
	connected = true;
	/* removed from the source list, or destroyed (its last scene item deleted) */
	static int removed = 1;
	signal_handler_connect(obs_get_signal_handler(), "source_remove", bus_removed, &removed);
	signal_handler_connect(obs_get_signal_handler(), "source_destroy", bus_removed, nullptr);
}

void SetFxBypass(obs_source_t *bus, bool on, bool withChildren)
{
	CheckFxBypass(bus);
	set_fx_bypass(bus, on, withChildren, true);
}

static void set_fx_bypass(obs_source_t *bus, bool on, bool withChildren, bool save)
{
	if (!IsBus(bus) || on == FxBypassed(bus))
		return;
	OBSDataAutoRelease priv = obs_source_get_private_settings(bus);
	int changed = 0;
	if (on) {
		std::vector<OBSSource> tracks = withChildren ? folder_tree(bus) : std::vector<OBSSource>{OBSSource(bus)};
		OBSDataArrayAutoRelease list = obs_data_array_create();
		for (OBSSource &t : tracks) {
			for (OBSSource &f : FxFilters(t)) {
				if (!obs_source_enabled(f))
					continue; /* already off: stays off when the bypass ends */
				OBSDataAutoRelease item = obs_data_create();
				obs_data_set_string(item, "src", obs_source_get_uuid(t));
				obs_data_set_string(item, "fx", obs_source_get_uuid(f));
				/* a copy of this bus matches its own FX by name, also once the original
				 * is gone (see CheckFxBypass) */
				obs_data_set_string(item, "name", obs_source_get_name(f));
				obs_data_array_push_back(list, item);
				obs_source_set_enabled(f, false);
				changed++;
			}
		}
		obs_data_set_array(priv, P_BYPASS_LIST, list);
		obs_data_set_bool(priv, P_BYPASS_CHILDREN, withChildren);
		obs_data_set_string(priv, P_BYPASS_OWNER, obs_source_get_uuid(bus));
		obs_data_set_bool(priv, P_BYPASS, true);
	} else {
		OBSDataArrayAutoRelease list = obs_data_get_array(priv, P_BYPASS_LIST);
		const size_t n = list ? obs_data_array_count(list) : 0;
		for (size_t i = 0; i < n; i++) {
			OBSDataAutoRelease item = obs_data_array_item(list, i);
			OBSSourceAutoRelease t = obs_get_source_by_uuid(obs_data_get_string(item, "src"));
			if (!t)
				continue; /* track removed meanwhile */
			OBSSource f = filter_by_uuid(t, obs_data_get_string(item, "fx"));
			if (f && !obs_source_enabled(f)) {
				obs_source_set_enabled(f, true);
				changed++;
			}
		}
		obs_data_erase(priv, P_BYPASS_LIST);
		obs_data_erase(priv, P_BYPASS_CHILDREN);
		obs_data_erase(priv, P_BYPASS_OWNER);
		obs_data_set_bool(priv, P_BYPASS, false);
	}
	blog(LOG_INFO, "[track] FX bypass of bus '%s' %s%s: %d FX turned %s", obs_source_get_name(bus),
	     on ? "on" : "off", on && withChildren ? " (with its tracks)" : "", changed, on ? "off" : "back on");
	if (!save)
		return;
	if (OBSBasic *main = OBSBasic::Get())
		main->SaveProject();
}

void OpenFx(obs_source_t *source, obs_source_t *filter, bool addFx)
{
	OBSBasic *main = OBSBasic::Get();
	if (!main || !source)
		return;
	main->CreateFiltersWindow(source);
	QPointer<OBSBasicFilters> win = main->GetFiltersWindow();
	if (!win)
		return;
	if (filter)
		win->SelectFilter(filter);
	if (addFx) /* after the window is up, so the menu opens over it */
		QTimer::singleShot(0, win, [win] {
			if (win)
				win->PopupAddAudioFilter();
		});
}

} // namespace Track

/* ------------------------------------------------------------------------------------------ */
/* FX slots                                                                                    */

namespace {
/* painted slot (no theme style: exact size at every zoom) */
class FxSlot : public QAbstractButton {
public:
	enum Kind { On, Off, Add, BypassOn, BypassOff };
	FxSlot(Kind k, QWidget *parent) : QAbstractButton(parent), kind(k)
	{
		setFocusPolicy(Qt::TabFocus);
		setCursor(Qt::PointingHandCursor);
		setAttribute(Qt::WA_Hover, true);
	}
	QSize sizeHint() const override { return QSize(60, 16); }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::Antialiasing);
		const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
		const bool hover = underMouse();
		QColor text;
		if (Console::Modern()) {
			/* flat insert slot: dark field, a blue bar on the left while the FX is on */
			const QColor accent = Console::Accent();
			if (kind == BypassOn || kind == BypassOff) {
				const bool lit = kind == BypassOn;
				p.setPen(QPen(Console::Warm(QColor(0x0d, 0x0e, 0x10)), 1));
				p.setBrush(lit ? QColor(0xf2, 0xc9, 0x4c) : (hover ? Console::Warm(QColor(0x44, 0x46, 0x4c)) : Console::Warm(QColor(0x3a, 0x3c, 0x41))));
				p.drawRoundedRect(r, 3, 3);
				text = lit ? QColor(0x1d, 0x17, 0x05) : Console::Warm(QColor(0xc4, 0xc7, 0xcc));
				p.setFont(Console::LabelFont(std::max(7.0, height() * 0.62), 700));
				p.setPen(text);
				p.drawText(r, Qt::AlignCenter, this->text());
			} else if (kind == Add) {
				p.setPen(QPen(hover ? Console::Warm(QColor(0x6e, 0x72, 0x7a)) : Console::Warm(QColor(0x3d, 0x3f, 0x44)), 1));
				p.setBrush(hover ? Console::Warm(QColor(0x2c, 0x2d, 0x31)) : Console::Warm(QColor(0x1e, 0x1f, 0x22)));
				p.drawRoundedRect(r, 3, 3);
				p.setFont(Console::LabelFont(std::max(7.0, height() * 0.68), 600));
				p.setPen(hover ? Console::Warm(QColor(0xe4, 0xe5, 0xe8)) : Console::Warm(QColor(0x80, 0x84, 0x8c)));
				p.drawText(r, Qt::AlignCenter, this->text());
			} else {
				const bool on = kind == On;
				p.setPen(QPen(Console::Warm(QColor(0x0d, 0x0e, 0x10)), 1));
				p.setBrush(hover ? Console::Warm(QColor(0x3a, 0x3c, 0x41)) : Console::Warm(QColor(0x31, 0x33, 0x37)));
				p.drawRoundedRect(r, 3, 3);
				const qreal bw = std::max(2.0, height() * 0.18);
				p.setPen(Qt::NoPen);
				p.setBrush(on ? accent : Console::Warm(QColor(0x4a, 0x4c, 0x52)));
				p.drawRoundedRect(QRectF(r.left() + 1.5, r.top() + 1.5, bw, r.height() - 3), 1, 1);
				QFont f = Console::LabelFont(std::max(7.0, height() * 0.68), 600);
				f.setStrikeOut(!on);
				p.setFont(f);
				p.setPen(on ? Console::Warm(QColor(0xe4, 0xe5, 0xe8)) : Console::Warm(QColor(0x6e, 0x72, 0x7a)));
				const QRectF tr = r.adjusted(bw + 5, 0, -2, 0);
				p.drawText(tr, Qt::AlignLeft | Qt::AlignVCenter,
					   QFontMetrics(f).elidedText(this->text(), Qt::ElideRight, (int)tr.width()));
			}
			if (hasFocus()) {
				p.setPen(QPen(QColor(Console::AccentText().red(), Console::AccentText().green(), Console::AccentText().blue(), Console::Burgundy() ? 170 : 160), 1));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 2, 2);
			}
			return;
		}
		if (Console::Desk()) {
			/* light insert keys on the metal panel: a green lamp while the FX is on */
			p.setPen(QPen(QColor(0x14, 0x14, 0x13), 1));
			if (kind == BypassOn || kind == BypassOff) {
				const bool lit = kind == BypassOn;
				p.setBrush(lit ? QColor(0xf2, 0xb8, 0x2a) : (hover ? QColor(0xf4, 0xf4, 0xf0) : QColor(0xe0, 0xe1, 0xdd)));
				p.drawRoundedRect(r, 1.5, 1.5);
				p.setFont(Console::LabelFont(std::max(7.0, height() * 0.62), 700));
				p.setPen(Console::Warm(QColor(0x22, 0x24, 0x26)));
				p.drawText(r, Qt::AlignCenter, this->text());
			} else if (kind == Add) {
				p.setPen(QPen(hover ? QColor(0xec, 0xeb, 0xe6) : QColor(0x8d, 0x8c, 0x86), 1, Qt::DashLine));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r, 1.5, 1.5);
				p.setFont(Console::LabelFont(std::max(7.0, height() * 0.68), 600));
				p.setPen(hover ? QColor(0xec, 0xeb, 0xe6) : QColor(0xb3, 0xb2, 0xac));
				p.drawText(r, Qt::AlignCenter, this->text());
			} else {
				const bool on = kind == On;
				p.setBrush(hover ? QColor(0xf4, 0xf4, 0xf0) : QColor(0xe6, 0xe7, 0xe3));
				p.drawRoundedRect(r, 1.5, 1.5);
				const qreal d = std::max(3.0, height() * 0.3);
				p.setPen(QPen(Console::Warm(QColor(0x3a, 0x3c, 0x3e)), 0.8));
				p.setBrush(on ? QColor(0x34, 0xc0, 0x4c) : Console::Warm(QColor(0x9a, 0x9d, 0xa0)));
				p.drawEllipse(QRectF(r.left() + 3, r.center().y() - d / 2, d, d));
				QFont f = Console::LabelFont(std::max(7.0, height() * 0.68), 600);
				f.setStrikeOut(!on);
				p.setFont(f);
				p.setPen(on ? Console::Warm(QColor(0x14, 0x15, 0x16)) : Console::Warm(QColor(0x7d, 0x80, 0x83)));
				const QRectF tr = r.adjusted(d + 6, 0, -2, 0);
				p.drawText(tr, Qt::AlignLeft | Qt::AlignVCenter,
					   QFontMetrics(f).elidedText(this->text(), Qt::ElideRight, (int)tr.width()));
			}
			if (hasFocus()) {
				p.setPen(QPen(QColor(0xe8, 0x6f, 0x2d, 200), 1));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 1, 1);
			}
			return;
		}
		if (kind == BypassOn || kind == BypassOff) {
			/* bus FX bypass key: amber lamp while the FX are bypassed */
			const bool lit = kind == BypassOn;
			QLinearGradient g(r.topLeft(), r.bottomLeft());
			g.setColorAt(0, lit ? QColor(0x5a, 0x3c, 0x12) : Console::Warm(QColor(0x1d, 0x21, 0x24)));
			g.setColorAt(1, lit ? QColor(0x3c, 0x27, 0x0b) : Console::Warm(QColor(0x15, 0x18, 0x1a)));
			p.setPen(QPen(lit ? QColor(0xf8, 0xac, 0x3d, 200) : Console::Warm(QColor(0x0a, 0x0d, 0x0f)), 1));
			p.setBrush(g);
			p.drawRoundedRect(r, 2, 2);
			text = lit ? (hover ? QColor(0xff, 0xe2, 0xb0) : QColor(0xf8, 0xac, 0x3d))
				   : (hover ? Console::Warm(QColor(0xd8, 0xdd, 0xe0)) : Console::Warm(QColor(0x7c, 0x86, 0x8d)));
			QFont f = Console::LabelFont(std::max(7.0, height() * 0.62), 700);
			p.setFont(f);
			p.setPen(text);
			p.drawText(r, Qt::AlignCenter, this->text());
			if (hasFocus()) {
				p.setPen(QPen(QColor(0xf8, 0xac, 0x3d, 140), 1));
				p.setBrush(Qt::NoBrush);
				p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 2, 2);
			}
			return;
		}
		if (kind == Add) {
			p.setPen(QPen(hover ? Console::Warm(QColor(0x6b, 0x76, 0x7d)) : Console::Warm(QColor(0x3e, 0x47, 0x4d)), 1, Qt::DashLine));
			p.setBrush(Qt::NoBrush);
			p.drawRoundedRect(r, 2, 2);
			text = hover ? Console::Warm(QColor(0xd8, 0xdd, 0xe0)) : Console::Warm(QColor(0x7c, 0x86, 0x8d));
		} else {
			QLinearGradient g(r.topLeft(), r.bottomLeft());
			if (kind == On) {
				g.setColorAt(0, Console::Warm(QColor(0x24, 0x34, 0x3a)));
				g.setColorAt(1, Console::Warm(QColor(0x17, 0x21, 0x26)));
				text = hover ? QColor(0xd6, 0xff, 0xe0) : QColor(0x9f, 0xe3, 0xb0);
			} else {
				g.setColorAt(0, Console::Warm(QColor(0x18, 0x1c, 0x1f)));
				g.setColorAt(1, Console::Warm(QColor(0x13, 0x16, 0x18)));
				text = hover ? Console::Warm(QColor(0x9a, 0xa3, 0xa8)) : Console::Warm(QColor(0x5d, 0x66, 0x6c));
			}
			p.setPen(QPen(Console::Warm(QColor(0x0a, 0x0d, 0x0f)), 1));
			p.setBrush(g);
			p.drawRoundedRect(r, 2, 2);
			/* on/off lamp dot */
			const qreal d = std::max(3.0, height() * 0.3);
			p.setPen(Qt::NoPen);
			p.setBrush(kind == On ? QColor(0x5d, 0xe0, 0x7a) : Console::Warm(QColor(0x3a, 0x40, 0x44)));
			p.drawEllipse(QRectF(r.left() + 3, r.center().y() - d / 2, d, d));
		}
		QFont f = Console::LabelFont(std::max(7.0, height() * 0.68), 600);
		f.setStrikeOut(kind == Off);
		p.setFont(f);
		p.setPen(text);
		QRectF tr = kind == Add ? r : r.adjusted(std::max(3.0, height() * 0.3) + 6, 0, -2, 0);
		const QString t = QFontMetrics(f).elidedText(this->text(), Qt::ElideRight, (int)tr.width());
		p.drawText(tr, (kind == Add ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter), t);
		if (hasFocus()) {
			p.setPen(QPen(QColor(0xf8, 0xac, 0x3d, 140), 1));
			p.setBrush(Qt::NoBrush);
			p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 2, 2);
		}
	}

private:
	Kind kind;
};
} // namespace

TrackFxBox::TrackFxBox(obs_source_t *source, bool vertical_, QWidget *parent)
	: QWidget(parent),
	  weak(OBSGetWeakRef(source)),
	  vertical(vertical_)
{
	box = vertical ? static_cast<QBoxLayout *>(new QVBoxLayout(this))
		       : static_cast<QBoxLayout *>(new QHBoxLayout(this));
	box->setContentsMargins(0, 0, 0, 0);
	box->setSpacing(vertical ? 1 : 3);
	Track::WatchBypassedBuses();
	setSizePolicy(vertical ? QSizePolicy::Fixed : QSizePolicy::Maximum, QSizePolicy::Fixed);
	Rebuild();
}

void TrackFxBox::FilterSignal(void *data, calldata_t *)
{
	QMetaObject::invokeMethod(static_cast<TrackFxBox *>(data), "Rebuild", Qt::QueuedConnection);
}

void TrackFxBox::ApplyZoom()
{
	Rebuild();
}

void TrackFxBox::Rebuild()
{
	OBSSourceAutoRelease src = OBSGetStrongRef(weak);
	sigs.clear();
	for (QAbstractButton *b : fxSlots) {
		b->hide();
		b->deleteLater();
	}
	fxSlots.clear();
	if (add) {
		add->hide();
		add->deleteLater();
		add = nullptr;
	}
	while (QLayoutItem *item = box->takeAt(0))
		delete item;
	if (!src)
		return;

	std::vector<OBSSource> fx = Track::FxFilters(src);
	if (!vertical) {
		/* rows: one compact key, "FX n" (click: open the chain, right-click: each FX on/off) */
		const int h = 20;
		auto *b = new FxSlot(fx.empty() ? FxSlot::Add : FxSlot::On, this);
		b->setText(fx.empty() ? QTStr("Track.FxAdd") : QString("FX %1").arg(fx.size()));
		QString tip = fx.empty() ? QTStr("Track.FxAddTip") : QString();
		for (OBSSource &f : fx) {
			tip += (tip.isEmpty() ? "" : "\n") + QString(obs_source_enabled(f) ? "\u25cf " : "\u25cb ") +
			       QT_UTF8(obs_source_get_name(f));
			signal_handler_t *sh = obs_source_get_signal_handler(f);
			sigs.emplace_back(sh, "enable", FilterSignal, this);
			sigs.emplace_back(sh, "rename", FilterSignal, this);
		}
		b->setToolTip(tip);
		b->setFixedSize(52, h);
		const bool empty = fx.empty();
		connect(b, &QAbstractButton::clicked, this, [this, empty] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			Track::OpenFx(s, nullptr, empty);
		});
		b->setContextMenuPolicy(Qt::CustomContextMenu);
		connect(b, &QWidget::customContextMenuRequested, this, [this, b] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			if (!s)
				return;
			QMenu menu; /* no parent: the strip may be deleted while it is open */
			for (OBSSource &f : Track::FxFilters(s)) {
				QAction *a = menu.addAction(QT_UTF8(obs_source_get_name(f)));
				a->setCheckable(true);
				a->setChecked(obs_source_enabled(f));
				OBSSource ff = f;
				connect(a, &QAction::toggled, &menu, [ff](bool on) {
					obs_source_set_enabled(ff, on);
					if (OBSBasic *main = OBSBasic::Get())
						main->SaveProject();
				});
			}
			menu.addSeparator();
			OBSSource src(s.Get());
			menu.addAction(QTStr("Track.FxAddMenu"), &menu, [src] { Track::OpenFx(src, nullptr, true); });
			menu.exec(b->mapToGlobal(QPoint(0, b->height())));
		});
		box->addWidget(b);
		fxSlots.push_back(b);
		if (QAbstractButton *byp = MakeBypassKey(src)) {
			byp->setFixedSize(36, h);
			box->addWidget(byp);
		}
		return;
	}

	/* fixed size: two FX slots and a third row ("+ FX", or "+N more" when there are more), so
	 * every strip keeps its fader at the same height */
	const size_t shown = std::min<size_t>(fx.size(), 2);
	const int w = vertical ? Console::Zi(Console::kStripWidth - 10) : 0;
	const int h = vertical ? std::max(9, Console::Zi(13)) : 18;

	for (size_t i = 0; i < shown; i++) {
		obs_source_t *f = fx[i];
		auto *b = new FxSlot(obs_source_enabled(f) ? FxSlot::On : FxSlot::Off, this);
		const QString name = QT_UTF8(obs_source_get_name(f));
		b->setText(name);
		b->setToolTip(QTStr("Track.FxTip").arg(name, obs_source_enabled(f) ? QTStr("Track.On") : QTStr("Track.Off")));
		OBSWeakSource wf = OBSGetWeakRef(f);
		connect(b, &QAbstractButton::clicked, this, [this, wf] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			Track::OpenFx(s, ff);
		});
		b->setContextMenuPolicy(Qt::CustomContextMenu);
		connect(b, &QWidget::customContextMenuRequested, this, [this, wf, b] {
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			if (ff)
				SlotMenu(ff, b);
		});
		signal_handler_t *sh = obs_source_get_signal_handler(f);
		sigs.emplace_back(sh, "enable", FilterSignal, this);
		sigs.emplace_back(sh, "rename", FilterSignal, this);
		if (vertical)
			b->setFixedSize(w, h);
		else
			b->setFixedSize(std::min(96, QFontMetrics(Console::LabelFont(h * 0.68, 600)).horizontalAdvance(name) + 22), h);
		box->addWidget(b);
		fxSlots.push_back(b);
	}

	const bool more = fx.size() > shown;
	add = new FxSlot(FxSlot::Add, this);
	add->setText(more ? QTStr("Track.FxMore").arg(fx.size() - shown)
			  : (fx.empty() ? QTStr("Track.FxAdd") : QString("+")));
	add->setToolTip(more ? QTStr("Track.FxMoreTip") : QTStr("Track.FxAddTip"));
	if (vertical) {
		add->setFixedSize(w, h);
	} else {
		QFontMetrics fm(Console::LabelFont(h * 0.68, 600));
		add->setFixedSize(std::max(20, fm.horizontalAdvance(add->text()) + 12), h);
	}
	connect(add, &QAbstractButton::clicked, this, [this, more] {
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		Track::OpenFx(s, nullptr, !more);
	});
	QAbstractButton *byp = MakeBypassKey(src);
	if (byp && vertical) {
		/* bus: the third row is shared with the FX bypass key */
		QFontMetrics fm(Console::LabelFont(std::max(7.0, h * 0.62), 700));
		const int bw = std::min(w / 2, fm.horizontalAdvance(byp->text()) + 8);
		byp->setFixedSize(bw, h);
		add->setFixedSize(w - bw - 2, h);
		auto *row = new QHBoxLayout;
		row->setContentsMargins(0, 0, 0, 0);
		row->setSpacing(2);
		row->addWidget(add);
		row->addWidget(byp);
		box->addLayout(row);
	} else {
		box->addWidget(add);
		if (byp) {
			byp->setFixedSize(36, h);
			box->addWidget(byp);
		}
	}
	if (vertical) {
		box->addStretch(1);
		setFixedSize(w, 3 * h + 2 * box->spacing());
	}
	if (QWidget *p = parentWidget())
		p->updateGeometry();
}

QAbstractButton *TrackFxBox::MakeBypassKey(obs_source_t *src)
{
	if (!Track::IsBus(src))
		return nullptr;
	Track::CheckFxBypass(src); /* a copy, an undo, or FX turned on by hand */
	const bool on = Track::FxBypassed(src);
	auto *b = new FxSlot(on ? FxSlot::BypassOn : FxSlot::BypassOff, this);
	b->setText(QStringLiteral("BYP"));
	b->setAccessibleName(QTStr("Track.BypassKey"));
	b->setToolTip(on ? QTStr(Track::FxBypassChildren(src) ? "Track.BypassOnTipAll" : "Track.BypassOnTipBus")
				   .arg(Track::FxBypassedCount(src))
			 : QTStr("Track.BypassOffTip"));
	fxSlots.push_back(b); /* deleted with the slots on the next rebuild */
	/* QPointer: the strip may be gone after a context menu's own event loop */
	auto refresh = [self = QPointer<TrackFxBox>(this)] {
		if (self)
			QMetaObject::invokeMethod(self, "Rebuild", Qt::QueuedConnection);
	};
	connect(b, &QAbstractButton::clicked, this, [this, refresh] {
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		if (!s)
			return;
		Track::SetFxBypass(s, !Track::FxBypassed(s), true);
		refresh();
	});
	b->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(b, &QWidget::customContextMenuRequested, this, [this, b, refresh] {
		OBSSourceAutoRelease s = OBSGetStrongRef(weak); /* before the menu: `this` is alive here */
		if (!s)
			return;
		OBSSource src(s.Get());
		const bool on = Track::FxBypassed(src);
		QMenu menu; /* no parent: the strip may be deleted while it is open */
		QAction *all = menu.addAction(QTStr("Track.BypassAll"));
		QAction *bus = menu.addAction(QTStr("Track.BypassBus"));
		QAction *back = menu.addAction(QTStr("Track.BypassEnd"));
		all->setEnabled(!on);
		bus->setEnabled(!on);
		back->setEnabled(on);
		QAction *picked = menu.exec(b->mapToGlobal(QPoint(0, b->height())));
		if (!picked)
			return;
		Track::SetFxBypass(src, picked != back, picked == all);
		refresh();
	});
	return b;
}

void TrackFxBox::SlotMenu(obs_source_t *filter, QAbstractButton *b)
{
	OBSSource f(filter);
	OBSSourceAutoRelease src = OBSGetStrongRef(weak);
	if (!src)
		return;
	OBSSource s(src.Get());
	QMenu menu; /* no parent: the strip may be deleted while it is open */
	QAction *toggle = menu.addAction(obs_source_enabled(f) ? QTStr("Track.FxBypass") : QTStr("Track.FxEnable"));
	QAction *open = menu.addAction(QTStr("Track.FxOpen"));
	menu.addSeparator();
	QAction *remove = menu.addAction(QTStr("Remove"));
	QAction *picked = menu.exec(b->mapToGlobal(QPoint(0, b->height())));
	if (!picked)
		return;
	if (picked == toggle) {
		obs_source_set_enabled(f, !obs_source_enabled(f));
		blog(LOG_INFO, "[track] FX '%s' on '%s' %s", obs_source_get_name(f), obs_source_get_name(s),
		     obs_source_enabled(f) ? "on" : "bypassed");
		if (OBSBasic *main = OBSBasic::Get())
			main->SaveProject();
	} else if (picked == open) {
		Track::OpenFx(s, f);
	} else if (picked == remove) {
		const QString text =
			QTStr("ConfirmRemove.Text").arg(QT_UTF8(obs_source_get_name(f)));
		if (QMessageBox::question(OBSBasic::Get(), QTStr("ConfirmRemove.Title"), text) != QMessageBox::Yes)
			return;
		blog(LOG_INFO, "[track] removed FX '%s' from '%s'", obs_source_get_name(f), obs_source_get_name(s));
		obs_source_filter_remove(s, f);
		if (OBSBasic *main = OBSBasic::Get())
			main->SaveProject();
	}
}

/* ------------------------------------------------------------------------------------------ */
/* ROUTE window                                                                                */

static std::map<obs_source_t *, QPointer<TrackRouteDialog>> g_routeDialogs;

void TrackRouteDialog::Open(obs_source_t *source, QWidget *parent)
{
	auto it = g_routeDialogs.find(source);
	/* the key is an address: a window left from a source that is gone (a new source can be
	 * at the same address) is not this source's */
	if (it != g_routeDialogs.end() && it->second &&
	    OBSSourceAutoRelease(OBSGetStrongRef(it->second->weak)) != source) {
		it->second->close();
		g_routeDialogs.erase(it);
		it = g_routeDialogs.end();
	}
	if (it != g_routeDialogs.end() && it->second) {
		it->second->show();
		it->second->raise();
		it->second->activateWindow();
		return;
	}
	auto *d = new TrackRouteDialog(source, parent);
	g_routeDialogs[source] = d;
	d->show();
}

TrackRouteDialog::~TrackRouteDialog()
{
	for (auto it = g_routeDialogs.begin(); it != g_routeDialogs.end();) {
		if (!it->second || it->second == this)
			it = g_routeDialogs.erase(it);
		else
			++it;
	}
}

void TrackRouteDialog::Changed(void *data, calldata_t *)
{
	QMetaObject::invokeMethod(static_cast<TrackRouteDialog *>(data), "QueueRebuild", Qt::QueuedConnection);
}

void TrackRouteDialog::QueueRebuild()
{
	if (rebuildQueued)
		return;
	rebuildQueued = true;
	QTimer::singleShot(0, this, [this] {
		rebuildQueued = false;
		RebuildSends();
		RebuildReceives();
	});
}

static QLabel *section_note(const QString &text)
{
	auto *l = new QLabel(text);
	l->setWordWrap(true);
	l->setStyleSheet("QLabel { color: #8c949a; }");
	return l;
}

TrackRouteDialog::TrackRouteDialog(obs_source_t *source, QWidget *parent)
	: QDialog(parent),
	  weak(OBSGetWeakRef(source))
{
	setAttribute(Qt::WA_DeleteOnClose, true);
	setWindowFlag(Qt::WindowContextHelpButtonHint, false);
	setWindowTitle(QTStr("Track.RouteTitle").arg(QT_UTF8(obs_source_get_name(source))));
	setMinimumWidth(560);

	auto *main = new QVBoxLayout(this);

	/* ---- input channels (sources whose audio comes in through libobs: not scenes, not MASTER) ---- */
	const uint32_t oflags = obs_source_get_output_flags(source);
	if ((oflags & OBS_SOURCE_AUDIO) && !(oflags & OBS_SOURCE_COMPOSITE) && !Track::IsMaster(source)) {
		auto *inBox = new QGroupBox(QTStr("Track.Input"));
		auto *ig = new QGridLayout(inBox);
		ig->addWidget(new QLabel(QTStr("Track.InputChannels")), 0, 0);
		auto *chans = new QComboBox;
		chans->addItem(QTStr("Track.InputStereo"), (int)OBS_INPUT_CHANNELS_STEREO);
		chans->addItem(QTStr("Track.InputMonoLeft"), (int)OBS_INPUT_CHANNELS_MONO_LEFT);
		chans->addItem(QTStr("Track.InputMonoRight"), (int)OBS_INPUT_CHANNELS_MONO_RIGHT);
		chans->addItem(QTStr("Track.InputMonoSum"), (int)OBS_INPUT_CHANNELS_MONO_SUM);
		chans->setCurrentIndex(std::max(0, chans->findData((int)obs_source_get_input_channels(source))));
		connect(chans, &QComboBox::currentIndexChanged, this, [this, chans](int) {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			if (!s)
				return;
			const auto mode = (obs_input_channels)chans->currentData().toInt();
			obs_source_set_input_channels(s, mode);
			blog(LOG_INFO, "[track] '%s' input channels: %d", obs_source_get_name(s), (int)mode);
			if (OBSBasic *mw = OBSBasic::Get())
				mw->SaveProject();
		});
		ig->addWidget(chans, 0, 1);
		ig->addWidget(section_note(QTStr("Track.InputNote")), 1, 0, 1, 2);

		/* the sound comes in on one side only (seen by libobs): offer the matching mono input */
		auto *sideRow = new QWidget;
		auto *sideLay = new QHBoxLayout(sideRow);
		sideLay->setContentsMargins(0, 0, 0, 0);
		auto *sideText = new QLabel;
		sideText->setWordWrap(true);
		sideText->setStyleSheet("QLabel { color: #ff8a5d; }");
		auto *sideFix = new QPushButton;
		sideFix->setAutoDefault(false);
		sideLay->addWidget(sideText, 1);
		sideLay->addWidget(sideFix);
		ig->addWidget(sideRow, 2, 0, 1, 2);
		sideRow->setVisible(false);
		connect(sideFix, &QPushButton::clicked, this, [this, chans] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			const int side = s ? obs_source_get_input_side(s) : 0;
			if (side)
				chans->setCurrentIndex(
					chans->findData((int)(side == 1 ? OBS_INPUT_CHANNELS_MONO_LEFT
									: OBS_INPUT_CHANNELS_MONO_RIGHT)));
		});

#ifdef _WIN32
		/* Windows inputs: the device's recording level vs unity (what a DAW gets through ASIO) */
		QLabel *lvValue = nullptr;
		QPushButton *lvFix = nullptr;
		if (strcmp(obs_source_get_unversioned_id(source), "wasapi_input_capture") == 0) {
			ig->addWidget(new QLabel(QTStr("Track.WinLevelRow")), 3, 0);
			auto *lvRow = new QWidget;
			auto *lvLay = new QHBoxLayout(lvRow);
			lvLay->setContentsMargins(0, 0, 0, 0);
			lvValue = new QLabel;
			lvValue->setWordWrap(true);
			lvFix = new QPushButton(QTStr("Track.WinLevelSet"));
			lvFix->setAutoDefault(false);
			lvLay->addWidget(lvValue, 1);
			lvLay->addWidget(lvFix);
			ig->addWidget(lvRow, 3, 1);
			connect(lvFix, &QPushButton::clicked, this, [this] {
				OBSSourceAutoRelease s = OBSGetStrongRef(weak);
				if (!s)
					return;
				OBSDataAutoRelease st = obs_source_get_settings(s);
				const char *id = obs_data_get_string(st, "device_id");
				float dB = 0.0f, unity = 0.0f, percent = 0.0f;
				if (GetCaptureDeviceLevel(id, dB, unity, percent) && SetCaptureDeviceLevel(id, unity))
					blog(LOG_INFO, "[track] '%s': Windows recording level %.1f dB -> %.1f dB",
					     obs_source_get_name(s), dB, unity);
			});
		}
#else
		QLabel *lvValue = nullptr;
		QPushButton *lvFix = nullptr;
#endif
		auto refreshInput = [this, sideRow, sideText, sideFix, lvValue, lvFix] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			if (!s)
				return;
			const int side = strcmp(obs_source_get_unversioned_id(s), "audio_bus_return") != 0
						 ? obs_source_get_input_side(s)
						 : 0; /* a bus track carries what its tracks send: not an input */
			if (side) {
				sideText->setText(
					QTStr("Track.InputSideRow")
						.arg(QTStr(side == 1 ? "Track.SideLeft" : "Track.SideRight")));
				sideFix->setText(QTStr("Track.InputSideFix")
							 .arg(QTStr(side == 1 ? "Track.InputMonoLeft"
									      : "Track.InputMonoRight")));
			}
			sideRow->setVisible(side != 0);
#ifdef _WIN32
			if (lvValue) {
				OBSDataAutoRelease st = obs_source_get_settings(s);
				float dB = 0.0f, unity = 0.0f, percent = 0.0f;
				if (GetCaptureDeviceLevel(obs_data_get_string(st, "device_id"), dB, unity, percent)) {
					const bool off = std::fabs(dB - unity) >= 0.5f;
					lvValue->setText(QTStr("Track.WinLevelValue")
								 .arg(QString::number(dB, 'f', 1))
								 .arg(QString::number(percent, 'f', 0)) +
							 "  " +
							 (off ? QTStr("Track.WinLevelOff")
									  .arg(QString::number(dB - unity, 'f', 1))
							      : QTStr("Track.WinLevelOk")));
					lvValue->setStyleSheet(off ? "QLabel { color: #ff8a5d; }"
								   : "QLabel { color: #9bd68f; }");
					lvFix->setEnabled(off);
				} else {
					lvValue->setText(QTStr("Track.WinLevelNone"));
					lvValue->setStyleSheet("QLabel { color: #8c949a; }");
					lvFix->setEnabled(false);
				}
			}
#else
			Q_UNUSED(lvValue);
			Q_UNUSED(lvFix);
#endif
		};
		refreshInput();
		auto *inputTimer = new QTimer(this);
		connect(inputTimer, &QTimer::timeout, this, refreshInput);
		inputTimer->start(1000);
		ig->setColumnStretch(1, 1);
		main->addWidget(inBox);
	}

	/* ---- output: master tracks 1-6, pan, monitoring ---- */
	auto *outBox = new QGroupBox(QTStr("Track.Output"));
	auto *og = new QGridLayout(outBox);
	og->addWidget(new QLabel(QTStr("Track.MasterTracks")), 0, 0);
	auto *tracks = new QHBoxLayout;
	OBSSource src(source);
	for (int i = 0; i < 6; i++) {
		auto *cb = new QCheckBox(QString::number(i + 1));
		cb->setChecked(obs_source_get_audio_mixers(source) & (1u << i));
		connect(cb, &QCheckBox::toggled, this, [this, i](bool on) {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			if (!s)
				return;
			uint32_t m = obs_source_get_audio_mixers(s);
			m = on ? (m | (1u << i)) : (m & ~(1u << i));
			obs_source_set_audio_mixers(s, m);
			if (OBSBasic *mw = OBSBasic::Get())
				mw->SaveProject();
		});
		tracks->addWidget(cb);
	}
	tracks->addStretch(1);
	og->addLayout(tracks, 0, 1);

	og->addWidget(new QLabel(QTStr("Track.Pan")), 1, 0);
	auto *panRow = new QHBoxLayout;
	auto *pan = new QSlider(Qt::Horizontal);
	pan->setRange(-100, 100);
	pan->setValue((int)std::lround(obs_source_get_balance_value(source) * 200.0 - 100.0));
	auto *panLabel = new QLabel;
	panLabel->setMinimumWidth(48);
	auto panText = [panLabel](int v) {
		panLabel->setText(v == 0 ? QTStr("Track.PanCenter")
					 : (v < 0 ? QString("L %1").arg(-v) : QString("R %1").arg(v)));
	};
	panText(pan->value());
	connect(pan, &QSlider::valueChanged, this, [this, panText](int v) {
		panText(v);
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		if (s)
			obs_source_set_balance_value(s, (float)((v + 100) / 200.0));
	});
	connect(pan, &QSlider::sliderReleased, this, [] {
		if (OBSBasic *mw = OBSBasic::Get())
			mw->SaveProject();
	});
	auto *panReset = new QPushButton(QTStr("Track.PanCenter"));
	panReset->setAutoDefault(false);
	connect(panReset, &QPushButton::clicked, pan, [pan] { pan->setValue(0); });
	panRow->addWidget(pan, 1);
	panRow->addWidget(panLabel);
	panRow->addWidget(panReset);
	og->addLayout(panRow, 1, 1);

	og->addWidget(new QLabel(QTStr("Basic.AdvAudio.Monitoring")), 2, 0);
	auto *mon = new QComboBox;
	mon->addItem(QTStr("Basic.AdvAudio.Monitoring.None"), (int)OBS_MONITORING_TYPE_NONE);
	mon->addItem(QTStr("Basic.AdvAudio.Monitoring.MonitorOnly"), (int)OBS_MONITORING_TYPE_MONITOR_ONLY);
	mon->addItem(QTStr("Basic.AdvAudio.Monitoring.Both"), (int)OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT);
	mon->setCurrentIndex(mon->findData((int)obs_source_get_monitoring_type(source)));
	mon->setEnabled(obs_audio_monitoring_available());
	connect(mon, &QComboBox::currentIndexChanged, this, [this, mon](int) {
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		if (!s)
			return;
		obs_source_set_monitoring_type(s, (obs_monitoring_type)mon->currentData().toInt());
		if (OBSBasic *mw = OBSBasic::Get())
			mw->SaveProject();
	});
	og->addWidget(mon, 2, 1);

	/* MASTER bus: off by default - the track goes straight to the output tracks */
	if (!Track::IsMaster(source)) {
		masterSend = new QCheckBox(QTStr("Track.MasterSend"));
		connect(masterSend, &QCheckBox::clicked, this, [this](bool on) {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			if (s && !Track::SetMasterSend(s, on))
				masterSend->setChecked(Track::MasterSend(s));
		});
		og->addWidget(masterSend, 3, 1);
	}
	main->addWidget(outBox);

	/* ---- sends ---- */
	auto *sendGroup = new QGroupBox(QTStr("Track.Sends"));
	auto *sl = new QVBoxLayout(sendGroup);
	sl->addWidget(section_note(QTStr("Track.SendsNote")));
	sendsBox = new QVBoxLayout;
	sl->addLayout(sendsBox);
	auto *addRow = new QHBoxLayout;
	auto *addSend = new QPushButton(QTStr("Track.AddSend"));
	addSend->setAutoDefault(false);
	connect(addSend, &QPushButton::clicked, this, &TrackRouteDialog::AddSendMenu);
	addRow->addWidget(addSend);
	addRow->addStretch(1);
	sl->addLayout(addRow);
	main->addWidget(sendGroup);

	/* ---- receives ---- */
	auto *recvGroup = new QGroupBox(QTStr("Track.Receives"));
	recvBox = new QVBoxLayout(recvGroup);
	main->addWidget(recvGroup);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
	main->addWidget(buttons);

	signal_handler_t *sh = obs_source_get_signal_handler(source);
	sigs.emplace_back(sh, "filter_add", Changed, this);
	sigs.emplace_back(sh, "filter_remove", Changed, this);
	sigs.emplace_back(sh, "reorder_filters", Changed, this);
	sigs.emplace_back(sh, "remove", [](void *data, calldata_t *) {
		QMetaObject::invokeMethod(static_cast<TrackRouteDialog *>(data), "close", Qt::QueuedConnection);
	}, this);

	RebuildSends();
	RebuildReceives();
	/* receives come from other tracks' filters: refresh them while the window is open */
	auto *poll = new QTimer(this);
	connect(poll, &QTimer::timeout, this, &TrackRouteDialog::RebuildReceives);
	poll->start(1500);
}

static void clear_layout(QLayout *l)
{
	while (QLayoutItem *item = l->takeAt(0)) {
		if (QWidget *w = item->widget())
			w->deleteLater();
		else if (QLayout *sub = item->layout())
			clear_layout(sub);
		delete item;
	}
}

void TrackRouteDialog::RebuildSends()
{
	OBSSourceAutoRelease src = OBSGetStrongRef(weak);
	clear_layout(sendsBox);
	/* keep only the source's own signals (the first four) */
	while (sigs.size() > 4)
		sigs.pop_back();
	if (!src)
		return;
	if (masterSend) {
		const bool inBus = (bool)Track::FolderParent(src);
		masterSend->setChecked(Track::MasterSend(src));
		masterSend->setEnabled(inBus ? masterSend->isChecked() : true);
		masterSend->setToolTip(QTStr(inBus ? "Track.MasterSendInBus" : "Track.MasterSendTip"));
	}
	std::vector<OBSSource> sends = Track::Sends(src);
	/* the send into MASTER is the "Master send" check above, not a send of its own */
	sends.erase(std::remove_if(sends.begin(), sends.end(),
				   [](const OBSSource &f) { return Track::IsMaster(Track::SendTarget(f)); }),
		    sends.end());
	if (sends.empty()) {
		sendsBox->addWidget(section_note(QTStr("Track.NoSends")));
		return;
	}
	for (OBSSource &f : sends) {
		obs_source_t *fp = f;
		OBSWeakSource wf = OBSGetWeakRef(fp);
		OBSDataAutoRelease st = obs_source_get_settings(fp);
		auto *row = new QHBoxLayout;

		auto *on = new QCheckBox(QString::fromUtf8("→ ") + Track::SendTargetName(fp));
		on->setChecked(obs_source_enabled(fp));
		on->setMinimumWidth(150);
		connect(on, &QCheckBox::toggled, this, [wf](bool v) {
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			if (ff)
				obs_source_set_enabled(ff, v);
			/* a "send only" send switched on puts the track into that bus: it leaves MASTER */
			if (ff && v)
				if (OBSSource parent = obs_filter_get_parent(ff); parent && Track::FolderParent(parent))
					Track::SetMasterSend(parent, false);
			if (OBSBasic *mw = OBSBasic::Get())
				mw->SaveProject();
		});
		row->addWidget(on);

		auto *level = new QSlider(Qt::Horizontal);
		level->setRange(-600, 120); /* 0.1 dB */
		level->setValue((int)std::lround(obs_data_get_double(st, S_LEVEL) * 10.0));
		level->setMinimumWidth(120);
		auto *levelLabel = new QLabel;
		levelLabel->setMinimumWidth(56);
		levelLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
		auto levelText = [levelLabel](int v) {
			levelLabel->setText(v <= -600 ? QString::fromUtf8("-∞ dB")
						      : QString("%1 dB").arg(v / 10.0, 0, 'f', 1));
		};
		levelText(level->value());
		connect(level, &QSlider::valueChanged, this, [wf, levelText](int v) {
			levelText(v);
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			if (!ff)
				return;
			OBSDataAutoRelease s = obs_source_get_settings(ff);
			obs_data_set_double(s, S_LEVEL, v <= -600 ? -100.0 : v / 10.0);
			obs_source_update(ff, s);
		});
		connect(level, &QSlider::sliderReleased, this, [] {
			if (OBSBasic *mw = OBSBasic::Get())
				mw->SaveProject();
		});
		row->addWidget(level, 1);
		row->addWidget(levelLabel);

		auto flag = [this, wf](const char *key, const QString &text, const QString &tip) {
			auto *cb = new QCheckBox(text);
			cb->setToolTip(tip);
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			OBSDataAutoRelease s = obs_source_get_settings(ff);
			cb->setChecked(obs_data_get_bool(s, key));
			std::string k = key;
			connect(cb, &QCheckBox::toggled, this, [wf, k](bool v) {
				OBSSourceAutoRelease f2 = OBSGetStrongRef(wf);
				if (!f2)
					return;
				OBSDataAutoRelease s2 = obs_source_get_settings(f2);
				obs_data_set_bool(s2, k.c_str(), v);
				obs_source_update(f2, s2);
				/* into a bus now: it leaves MASTER (the bus track's Master send decides),
				 * or it would be heard twice - through the bus and through MASTER */
				if (k == S_SEND_ONLY && v)
					if (OBSSource parent = obs_filter_get_parent(f2); parent && Track::FolderParent(parent))
						Track::SetMasterSend(parent, false);
				/* "send only" moves the track in or out of a bus folder: relayout the mixer */
				if (OBSBasic *mw = OBSBasic::Get()) {
					mw->RequestMixerRelayout();
					mw->SaveProject();
				}
			});
			return cb;
		};
		row->addWidget(flag(S_POST_FADER, QTStr("Track.PostFader"), QTStr("Track.PostFaderTip")));
		row->addWidget(flag(S_SEND_ONLY, QTStr("Track.SendOnly"), QTStr("Track.SendOnlyTip")));

		auto *edit = new QPushButton(QTStr("Track.SendEdit"));
		edit->setAutoDefault(false);
		connect(edit, &QPushButton::clicked, this, [this, wf] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			Track::OpenFx(s, ff);
		});
		row->addWidget(edit);
		auto *del = new QPushButton(QString::fromUtf8("✕"));
		del->setAutoDefault(false);
		del->setFixedWidth(28);
		del->setToolTip(QTStr("Remove"));
		connect(del, &QPushButton::clicked, this, [this, wf] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			OBSSourceAutoRelease ff = OBSGetStrongRef(wf);
			if (s && ff) {
				blog(LOG_INFO, "[track] removed send '%s' from '%s'", obs_source_get_name(ff),
				     obs_source_get_name(s));
				obs_source_filter_remove(s, ff);
				if (OBSBasic *mw = OBSBasic::Get())
					mw->SaveProject();
			}
		});
		row->addWidget(del);
		sendsBox->addLayout(row);

		signal_handler_t *fsh = obs_source_get_signal_handler(fp);
		sigs.emplace_back(fsh, "enable", Changed, this);
		sigs.emplace_back(fsh, "rename", Changed, this);
	}
}

void TrackRouteDialog::RebuildReceives()
{
	OBSSourceAutoRelease src = OBSGetStrongRef(weak);
	if (!src) {
		/* the track is gone (its scene item deleted: no "remove" signal for an input) */
		QMetaObject::invokeMethod(this, "close", Qt::QueuedConnection);
		return;
	}
	struct Rx {
		QString from;
		bool on;
		double db;
		bool only;
	};
	struct Ctx {
		obs_source_t *self;
		std::vector<Rx> list;
	} ctx{src, {}};
	obs_enum_sources(
		[](void *param, obs_source_t *s) {
			auto *c = static_cast<Ctx *>(param);
			for (OBSSource &f : Track::Sends(s)) {
				if (Track::SendTarget(f).Get() != c->self)
					continue;
				OBSDataAutoRelease st = obs_source_get_settings(f);
				c->list.push_back({QT_UTF8(obs_source_get_name(s)), obs_source_enabled(f),
						   obs_data_get_double(st, S_LEVEL), obs_data_get_bool(st, S_SEND_ONLY)});
			}
			return true;
		},
		&ctx);

	/* unchanged: leave the widgets alone (this runs on a timer) */
	QString sig;
	for (const Rx &r : ctx.list)
		sig += QString("%1|%2|%3|%4;").arg(r.from).arg(r.on).arg(r.db).arg(r.only);
	if (property("rxSig").toString() == sig && recvBox->count())
		return;
	setProperty("rxSig", sig);

	clear_layout(recvBox);
	if (ctx.list.empty()) {
		recvBox->addWidget(section_note(QTStr("Track.NoReceives")));
		return;
	}
	for (const Rx &r : ctx.list) {
		QString line = QString::fromUtf8("← %1   %2 dB").arg(r.from).arg(r.db, 0, 'f', 1);
		if (r.only)
			line += "   [" + QTStr("Track.InBus") + "]";
		if (!r.on)
			line += "   (" + QTStr("Track.Off") + ")";
		recvBox->addWidget(new QLabel(line));
	}
}

void TrackRouteDialog::AddSendMenu()
{
	OBSSourceAutoRelease src = OBSGetStrongRef(weak);
	if (!src)
		return;
	obs_source_t *self = src;
	struct Ctx {
		obs_source_t *self;
		std::vector<OBSSource> list;
	} ctx{self, {}};
	obs_enum_sources(
		[](void *param, obs_source_t *s) {
			auto *c = static_cast<Ctx *>(param);
			if (s == c->self || !(obs_source_get_output_flags(s) & OBS_SOURCE_AUDIO))
				return true;
			if (Track::IsMaster(s))
				return true; /* MASTER: the "Master send" check */
			std::set<obs_source_t *> seen;
			if (Track::reaches(s, c->self, seen))
				return true; /* it already sends (maybe through others) into this track */
			c->list.emplace_back(s);
			return true;
		},
		&ctx);
	std::sort(ctx.list.begin(), ctx.list.end(), [](const OBSSource &a, const OBSSource &b) {
		return QT_UTF8(obs_source_get_name(a)).localeAwareCompare(QT_UTF8(obs_source_get_name(b))) < 0;
	});

	QMenu menu; /* no parent: the window may close (source removed) while it is open */
	/* a new, empty FX track (reverb, delay...) fed by this send - as a DAW send to a new track */
	QAction *newTrack = menu.addAction(QTStr("Track.NewFxTrack"));
	connect(newTrack, &QAction::triggered, this, [this] {
		QPointer<TrackRouteDialog> self(this);
		bool ok = false;
		const QString name = QInputDialog::getText(this, QTStr("Track.NewFxTrackTitle"),
							   QTStr("Track.NewFxTrackText"), QLineEdit::Normal,
							   QStringLiteral("FX"), &ok)
					     .trimmed();
		if (!self) /* the window closed meanwhile (its track was removed) */
			return;
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		if (!ok || name.isEmpty() || !s)
			return;
		OBSSource bus = Track::CreateBusTrack(name);
		if (!bus)
			return;
		Track::add_send(s, bus, false);
		if (OBSBasic *mw = OBSBasic::Get())
			mw->SaveProject();
		Track::OpenFx(bus, nullptr, true); /* pick its effect */
	});
	menu.addSeparator();
	for (OBSSource &t : ctx.list) {
		QAction *a = menu.addAction(QT_UTF8(obs_source_get_name(t)));
		OBSWeakSource wt = OBSGetWeakRef(t);
		connect(a, &QAction::triggered, this, [this, wt] {
			OBSSourceAutoRelease s = OBSGetStrongRef(weak);
			OBSSourceAutoRelease target = OBSGetStrongRef(wt);
			if (s && target) {
				Track::add_send(s, target, false);
				if (OBSBasic *mw = OBSBasic::Get())
					mw->SaveProject();
			}
		});
	}
	if (ctx.list.empty())
		menu.addAction(QTStr("Track.NoTargets"))->setEnabled(false);
	menu.addSeparator();
	QAction *device = menu.addAction(QTStr("Track.SendToDevice"));
	connect(device, &QAction::triggered, this, [this] {
		OBSSourceAutoRelease s = OBSGetStrongRef(weak);
		if (!s)
			return;
		OBSDataAutoRelease st = obs_data_create();
		obs_data_set_int(st, S_KIND, 2);
		const QString name = Track::unique_filter_name(s, QTStr("Track.DeviceSendName"));
		OBSSourceAutoRelease f = obs_source_create(SEND_ID, QT_TO_UTF8(name), st, nullptr);
		if (!f)
			return;
		obs_source_filter_add(s, f);
		Track::OpenFx(s, f); /* pick the device in its settings */
	});
	menu.exec(QCursor::pos());
}
