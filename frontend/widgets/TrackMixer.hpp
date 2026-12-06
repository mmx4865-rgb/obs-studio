/******************************************************************************
    StudioPulse (DAW): the audio mixer as DAW tracks - track colour, insert FX
    slots, the ROUTE window (output tracks, monitoring, sends, receives) and bus
    (folder) tracks built on the "send to input device" filter.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <obs.hpp>

#include <QColor>
#include <QDialog>
#include <QPointer>
#include <QWidget>

#include <vector>

class QBoxLayout;
class QPushButton;
class QVBoxLayout;
class QGridLayout;
class QLabel;

namespace Track {

/* track colour (private setting "track_color", saved with the scene collection); invalid = none */
QColor Color(obs_source_t *source);
void SetColor(obs_source_t *source, const QColor &color);
const std::vector<QColor> &Palette();

/* the "send to input device" filter id */
bool IsSend(obs_source_t *filter);
/* insert FX: the source's audio filters except sends, in chain order */
std::vector<OBSSource> FxFilters(obs_source_t *source);
std::vector<OBSSource> Sends(obs_source_t *source);
/* Sends come after the FX, as in a DAW (post-FX sends). A filter just added (or re-added by an
 * undo) lands at the end of the list, behind the sends: move it up in front of them. */
void PlaceBeforeSends(obs_source_t *source, obs_source_t *filter);
/* A send-only send (MASTER / bus) with FX after it gives the mix the sound before those FX, and
 * their output is only monitored: move such sends to the end. allSends: every send (a reverb
 * send in front of a compressor got the sound before its gain). Not when a following FX is a
 * VST3 bridge ("also output the dry sound"): that order can be deliberate. */
void RepairSendOrder(obs_source_t *source, bool allSends = false);
/* after loading a collection: send-only sends always; once per collection (collections made
 * before sends were kept after the FX) every send, as a DAW's post-FX sends */
void RepairSendOrderAll();
/* where a send goes: the target source (KIND_SOURCE), or null (device / not found) */
OBSSource SendTarget(obs_source_t *send);
QString SendTargetName(obs_source_t *send);

/* folder (bus) membership: a track is in the bus it sends to "send only" (it is heard
 * only through that bus, like a child of a folder track in a DAW) */
OBSSource FolderParent(obs_source_t *source);
bool Collapsed(obs_source_t *bus);
void SetCollapsed(obs_source_t *bus, bool collapsed);

/* put a track into a bus: a post-fader, send-only send at 0 dB (an existing send to that bus is
 * reused). Leaving the bus removes the send-only sends. */
bool CanGoInto(obs_source_t *source, obs_source_t *bus); /* false if it would make a loop */
bool PutIntoBus(obs_source_t *source, obs_source_t *bus);
void RemoveFromBus(obs_source_t *source);
/* a new empty bus track (a Bus Return), added to the current scene */
OBSSource CreateBusTrack(const QString &name);

/* MASTER bus: a Bus Return on output channel kMasterChannel (always in the mix, whatever the
 * scene). Tracks with "Master send" go through it - and its FX - instead of straight to the
 * output tracks; the others go out directly, as before. */
/* a high channel: the low ones (7 and up) are taken by plug-ins such as downstream keyers */
constexpr uint32_t kMasterChannel = 62;
bool IsMaster(obs_source_t *source);
OBSSource Master();       /* null if not created yet */
OBSSource EnsureMaster(); /* find (loaded collection) or create, and put it on its channel */
bool MasterSend(obs_source_t *source);
/* false if not possible (the track is in a bus: the bus decides) */
bool SetMasterSend(obs_source_t *source, bool on);

/* "Headphones = MASTER" (libobs obs_set_monitor_master_only): tracks that go into a bus are heard
 * only through it. Every bus that goes straight out (MASTER, or a bus without Master send) must
 * then be monitored itself: on turns their monitoring on where it was off (remembered), off puts
 * back what it changed. Call again (on) after the routing changed or a collection was loaded. */
void ApplyMonitorMasterMode(bool on);
/* the MON key on the MASTER strip: applies the mode, keeps it applied while on (routing changes),
 * saves it, and tells the UI (ConsoleBus::MonitorMasterChanged) */
void SetMonitorMasterMode(bool on);

/* bus (folder) tracks: Bus Returns other than MASTER */
bool IsBus(obs_source_t *source);
/* FX bypass of a bus: turns off the FX that are on - on the bus and, withChildren, on the
 * tracks in it (nested buses too) - and remembers them; off turns exactly those back on.
 * Faders, sends and routing stay as they are. Saved with the scene collection. */
bool FxBypassed(obs_source_t *bus);
int FxBypassedCount(obs_source_t *bus);
bool FxBypassChildren(obs_source_t *bus);
void SetFxBypass(obs_source_t *bus, bool on, bool withChildren = true);
/* fix a bus's bypass record that no longer matches (a pasted copy, an undo, FX on again) */
void CheckFxBypass(obs_source_t *bus);
/* once: a bypassed bus that is removed turns its FX back on first */
void WatchBypassedBuses();

/* open the filters window of `source` with `filter` selected (null: just open it); addFx: also pop
 * up the "add audio filter" menu */
void OpenFx(obs_source_t *source, obs_source_t *filter, bool addFx = false);

} // namespace Track

/* Insert FX slots on a strip / row: one slot per audio filter (lit when on), "+ FX" at the end.
 * Click: open the filter. Right-click: on/off, open, remove. */
class TrackFxBox : public QWidget {
	Q_OBJECT
public:
	TrackFxBox(obs_source_t *source, bool vertical, QWidget *parent = nullptr);

public slots: /* invoked by name (queued from libobs signals) */
	void Rebuild();

public:
	void ApplyZoom();

private:
	OBSWeakSource weak;
	bool vertical;
	QBoxLayout *box;
	std::vector<OBSSignal> sigs;
	std::vector<class QAbstractButton *> fxSlots;
	class QAbstractButton *add = nullptr;
	static void FilterSignal(void *data, calldata_t *);
	void SlotMenu(obs_source_t *filter, class QAbstractButton *b);
	/* bus tracks: the FX bypass key (null for other tracks) */
	class QAbstractButton *MakeBypassKey(obs_source_t *src);
};

/* ROUTE window of one track: output tracks 1-6 (master), pan, monitoring, sends and receives */
class TrackRouteDialog : public QDialog {
	Q_OBJECT
public:
	static void Open(obs_source_t *source, QWidget *parent);
	~TrackRouteDialog();

private:
	explicit TrackRouteDialog(obs_source_t *source, QWidget *parent);
	OBSWeakSource weak;
	class QCheckBox *masterSend = nullptr;
	QVBoxLayout *sendsBox = nullptr;
	QVBoxLayout *recvBox = nullptr;
	std::vector<OBSSignal> sigs;
	bool rebuildQueued = false;
	static void Changed(void *data, calldata_t *);

private slots: /* invoked by name (queued from libobs signals) */
	void QueueRebuild();

private:
	void RebuildSends();
	void RebuildReceives();
	void AddSendMenu();
};
