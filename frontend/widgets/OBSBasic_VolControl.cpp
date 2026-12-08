/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>
                          Zachary Lund <admin@computerquip.com>
                          Philippe Groarke <philippe.groarke@gmail.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "OBSBasic.hpp"

#include <algorithm>
#include <functional>
#include <climits>

#include <widgets/VolControl.hpp>
#include <widgets/ConsoleWidgets.hpp>
#include <widgets/MonitorVolume.hpp>
#include <widgets/TrackMixer.hpp>
#include <dialogs/OBSBasicFilters.hpp>
#include <QResizeEvent>
#include <QInputDialog>
#include <QMenu>
#include <QPainter>
#include <map>
#include <set>
#include <widgets/OBSBasicStatusBar.hpp>
#include <qt-wrappers.hpp>
#include <QMessageBox>
#include <QMenuBar>
#include <QActionGroup>
#include <QTimer>
#include <cstring>

extern bool restart;

using namespace std;

void OBSBasic::UpdateVolumeControlsDecayRate()
{
	double meterDecayRate = config_get_double(activeConfiguration, "Audio", "MeterDecayRate");

	for (size_t i = 0; i < volumes.size(); i++) {
		volumes[i]->SetMeterDecayRate(meterDecayRate);
	}
}

void OBSBasic::UpdateVolumeControlsPeakMeterType()
{
	uint32_t peakMeterTypeIdx = config_get_uint(activeConfiguration, "Audio", "PeakMeterType");

	enum obs_peak_meter_type peakMeterType;
	switch (peakMeterTypeIdx) {
	case 0:
		peakMeterType = SAMPLE_PEAK_METER;
		break;
	case 1:
		peakMeterType = TRUE_PEAK_METER;
		break;
	default:
		peakMeterType = SAMPLE_PEAK_METER;
		break;
	}

	for (size_t i = 0; i < volumes.size(); i++) {
		volumes[i]->setPeakMeterType(peakMeterType);
	}
}

void OBSBasic::ClearVolumeControls()
{
	for (VolControl *vol : volumes)
		delete vol;

	volumes.clear();
}

void OBSBasic::RefreshVolumeColors()
{
	for (VolControl *vol : volumes) {
		vol->refreshColors();
	}
}

void OBSBasic::HideAudioControl()
{
	QAction *action = reinterpret_cast<QAction *>(sender());
	VolControl *vol = action->property("volControl").value<VolControl *>();
	obs_source_t *source = vol->GetSource();

	if (!SourceMixerHidden(source)) {
		if (obs_source_get_monitor_solo(source)) { /* a hidden strip could not be un-soloed */
			obs_source_set_monitor_solo(source, false);
			emit ConsoleBus::Get()->SoloChanged();
		}
		SetSourceMixerHidden(source, true);
		DeactivateAudioSource(source);
	}
}

void OBSBasic::UnhideAllAudioControls()
{
	auto UnhideAudioMixer = [this](obs_source_t *source) /* -- */
	{
		if (!obs_source_active(source))
			return true;
		if (!SourceMixerHidden(source))
			return true;

		SetSourceMixerHidden(source, false);
		ActivateAudioSource(source);
		return true;
	};

	using UnhideAudioMixer_t = decltype(UnhideAudioMixer);

	auto PreEnum = [](void *data, obs_source_t *source) -> bool /* -- */
	{
		return (*static_cast<UnhideAudioMixer_t *>(data))(source);
	};

	obs_enum_sources(PreEnum, &UnhideAudioMixer);
}

void OBSBasic::ToggleHideMixer()
{
	OBSSceneItem item = GetCurrentSceneItem();
	OBSSource source = obs_sceneitem_get_source(item);

	if (!SourceMixerHidden(source)) {
		SetSourceMixerHidden(source, true);
		DeactivateAudioSource(source);
	} else {
		SetSourceMixerHidden(source, false);
		ActivateAudioSource(source);
	}
}

void OBSBasic::LockVolumeControl(bool lock)
{
	QAction *action = reinterpret_cast<QAction *>(sender());
	VolControl *vol = action->property("volControl").value<VolControl *>();
	obs_source_t *source = vol->GetSource();

	OBSDataAutoRelease priv_settings = obs_source_get_private_settings(source);
	obs_data_set_bool(priv_settings, "volume_locked", lock);

	vol->EnableSlider(!lock);
}

void OBSBasic::VolControlContextMenu()
{
	VolControl *vol = reinterpret_cast<VolControl *>(sender());
	QPointer<VolControl> volGuard(vol); /* the strip may go while the menu (or a dialog in it) is open */

	/* ------------------- */

	QAction lockAction(QTStr("LockVolume"), this);
	lockAction.setCheckable(true);
	lockAction.setChecked(SourceVolumeLocked(vol->GetSource()));

	QAction hideAction(QTStr("Hide"), this);
	QAction unhideAllAction(QTStr("UnhideAll"), this);
	QAction mixerRenameAction(QTStr("Rename"), this);

	QAction copyFiltersAction(QTStr("Copy.Filters"), this);
	QAction pasteFiltersAction(QTStr("Paste.Filters"), this);

	QAction filtersAction(QTStr("Filters"), this);
	QAction propertiesAction(QTStr("Properties"), this);
	QAction advPropAction(QTStr("Basic.MainMenu.Edit.AdvAudio"), this);

	QAction moveEarlierAction(QTStr("Mixer.MoveEarlier"), this);
	QAction moveLaterAction(QTStr("Mixer.MoveLater"), this);
	QAction resetOrderAction(QTStr("Mixer.ResetOrder"), this);
	{
		auto pos = std::find(volumes.begin(), volumes.end(), vol);
		moveEarlierAction.setEnabled(pos != volumes.begin());
		moveLaterAction.setEnabled(pos != volumes.end() && pos + 1 != volumes.end());
	}
	connect(&moveEarlierAction, &QAction::triggered, this, [this, vol]() {
		auto pos = std::find(volumes.begin(), volumes.end(), vol);
		if (pos != volumes.end() && pos != volumes.begin())
			MoveVolControl(vol->GetSource(), *(pos - 1), false);
	});
	connect(&moveLaterAction, &QAction::triggered, this, [this, vol]() {
		auto pos = std::find(volumes.begin(), volumes.end(), vol);
		if (pos != volumes.end() && pos + 1 != volumes.end())
			MoveVolControl(vol->GetSource(), *(pos + 1), true);
	});
	connect(&resetOrderAction, &QAction::triggered, this, [this]() {
		/* every source, including hidden / inactive ones */
		obs_enum_sources(
			[](void *, obs_source_t *src) {
				OBSDataAutoRelease priv = obs_source_get_private_settings(src);
				obs_data_erase(priv, "mixer_order");
				return true;
			},
			nullptr);
		std::vector<VolControl *> old;
		old.swap(volumes);
		for (VolControl *v : old)
			InsertVolControlOrdered(v);
		LayoutVolControls();
		SaveProject();
	});

	QAction toggleControlLayoutAction(QTStr("VerticalLayout"), this);
	toggleControlLayoutAction.setCheckable(true);
	toggleControlLayoutAction.setChecked(
		config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl"));

	/* ------------------- */

	connect(&hideAction, &QAction::triggered, this, &OBSBasic::HideAudioControl, Qt::DirectConnection);
	connect(&unhideAllAction, &QAction::triggered, this, &OBSBasic::UnhideAllAudioControls, Qt::DirectConnection);
	connect(&lockAction, &QAction::toggled, this, &OBSBasic::LockVolumeControl, Qt::DirectConnection);
	connect(&mixerRenameAction, &QAction::triggered, this, &OBSBasic::MixerRenameSource, Qt::DirectConnection);

	connect(&copyFiltersAction, &QAction::triggered, this, &OBSBasic::AudioMixerCopyFilters, Qt::DirectConnection);
	connect(&pasteFiltersAction, &QAction::triggered, this, &OBSBasic::AudioMixerPasteFilters,
		Qt::DirectConnection);

	connect(&filtersAction, &QAction::triggered, this, &OBSBasic::GetAudioSourceFilters, Qt::DirectConnection);
	connect(&propertiesAction, &QAction::triggered, this, &OBSBasic::GetAudioSourceProperties,
		Qt::DirectConnection);
	connect(&advPropAction, &QAction::triggered, this, &OBSBasic::on_actionAdvAudioProperties_triggered,
		Qt::DirectConnection);

	/* ------------------- */

	connect(&toggleControlLayoutAction, &QAction::changed, this, &OBSBasic::ToggleVolControlLayout,
		Qt::DirectConnection);

	/* ------------------- */

	hideAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));
	lockAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));
	mixerRenameAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));

	copyFiltersAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));
	pasteFiltersAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));

	filtersAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));
	propertiesAction.setProperty("volControl", QVariant::fromValue<VolControl *>(vol));

	/* ------------------- */

	copyFiltersAction.setEnabled(obs_source_filter_count(vol->GetSource()) > 0);
	pasteFiltersAction.setEnabled(!obs_weak_source_expired(copyFiltersSource));

	QMenu popup;
	vol->SetContextMenu(&popup);

	/* ---- track (StudioPulse DAW) ---- */
	OBSSource trackSrc = vol->GetSource();
	popup.addAction(QTStr("Track.RouteMenu"), this, [this, trackSrc] { TrackRouteDialog::Open(trackSrc, this); });
	popup.addAction(QTStr("Track.FxAddMenu"), this, [trackSrc] { Track::OpenFx(trackSrc, nullptr, true); });
	QMenu *colorMenu = popup.addMenu(QTStr("Track.ColorMenu"));
	for (const QColor &c : Track::Palette()) {
		QPixmap pm(16, 16);
		pm.fill(c);
		QAction *a = colorMenu->addAction(QIcon(pm), c.name());
		a->setCheckable(true);
		a->setChecked(Track::Color(trackSrc) == c);
		connect(a, &QAction::triggered, this, [this, trackSrc, c] {
			Track::SetColor(trackSrc, c);
			LayoutVolControls();
			for (VolControl *v : volumes)
				v->RefreshTrackColor();
			SaveProject();
		});
	}
	colorMenu->addSeparator();
	colorMenu->addAction(QTStr("Track.NoColor"), this, [this, trackSrc] {
		Track::SetColor(trackSrc, QColor());
		LayoutVolControls();
		for (VolControl *v : volumes)
			v->RefreshTrackColor();
		SaveProject();
	});
	QMenu *busMenu = popup.addMenu(QTStr("Track.IntoBusMenu"));
	{
		OBSSource cur = Track::FolderParent(trackSrc);
		for (VolControl *other : volumes) {
			obs_source_t *b = other->GetSource();
			if (b == trackSrc.Get())
				continue;
			/* a bus inside this track (directly or deeper) cannot hold it */
			if (!Track::CanGoInto(trackSrc, b)) /* it sends into this track: a loop */
				continue;
			QAction *a = busMenu->addAction(QT_UTF8(obs_source_get_name(b)));
			a->setCheckable(true);
			a->setChecked(cur.Get() == b);
			OBSSource bus(b);
			connect(a, &QAction::triggered, this, [this, trackSrc, bus] {
				Track::PutIntoBus(trackSrc, bus);
				RequestMixerRelayout();
			});
		}
		busMenu->addSeparator();
		busMenu->addAction(QTStr("Track.NewBus"), this, [this, trackSrc] {
			bool ok = false;
			const QString name = QInputDialog::getText(this, QTStr("Track.NewBusTitle"),
								   QTStr("Track.NewBusText"), QLineEdit::Normal,
								   QStringLiteral("BUS"), &ok)
						     .trimmed();
			if (!ok || name.isEmpty())
				return;
			OBSSource bus = Track::CreateBusTrack(name);
			if (bus) {
				Track::PutIntoBus(trackSrc, bus);
				RequestMixerRelayout();
			}
		});
	}
	QAction *outOfBus = popup.addAction(QTStr("Track.OutOfBus"), this, [this, trackSrc] {
		Track::RemoveFromBus(trackSrc);
		RequestMixerRelayout();
	});
	outOfBus->setEnabled(Track::FolderParent(trackSrc) != nullptr);
	QAction *masterSend = popup.addAction(QTStr("Track.MasterSend"), this, [this, trackSrc](bool on) {
		Track::SetMasterSend(trackSrc, on);
		RequestMixerRelayout();
	});
	masterSend->setCheckable(true);
	masterSend->setChecked(Track::MasterSend(trackSrc));
	/* in a bus: the bus track's own Master send decides (it can still be switched off) */
	masterSend->setEnabled(!Track::FolderParent(trackSrc) || masterSend->isChecked());
	popup.addSeparator();

	popup.addAction(&lockAction);
	popup.addSeparator();
	popup.addAction(&unhideAllAction);
	popup.addAction(&hideAction);
	popup.addAction(&mixerRenameAction);
	popup.addSeparator();
	popup.addAction(&copyFiltersAction);
	popup.addAction(&pasteFiltersAction);
	popup.addSeparator();
	popup.addAction(&moveEarlierAction);
	popup.addAction(&moveLaterAction);
	popup.addAction(&resetOrderAction);
	popup.addSeparator();
	popup.addAction(&toggleControlLayoutAction);
	popup.addSeparator();
	popup.addAction(&filtersAction);
	popup.addAction(&propertiesAction);
	popup.addAction(&advPropAction);

	// toggleControlLayoutAction deletes and re-creates the volume controls
	// meaning that "vol" would be pointing to freed memory.
	if (popup.exec(QCursor::pos()) != &toggleControlLayoutAction && volGuard)
		vol->SetContextMenu(nullptr);
}

void OBSBasic::on_hMixerScrollArea_customContextMenuRequested()
{
	StackedMixerAreaContextMenuRequested();
}

void OBSBasic::on_vMixerScrollArea_customContextMenuRequested()
{
	StackedMixerAreaContextMenuRequested();
}

void OBSBasic::StackedMixerAreaContextMenuRequested()
{
	QAction unhideAllAction(QTStr("UnhideAll"), this);

	QAction advPropAction(QTStr("Basic.MainMenu.Edit.AdvAudio"), this);

	QAction toggleControlLayoutAction(QTStr("VerticalLayout"), this);
	toggleControlLayoutAction.setCheckable(true);
	toggleControlLayoutAction.setChecked(
		config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl"));

	/* ------------------- */

	connect(&unhideAllAction, &QAction::triggered, this, &OBSBasic::UnhideAllAudioControls, Qt::DirectConnection);

	connect(&advPropAction, &QAction::triggered, this, &OBSBasic::on_actionAdvAudioProperties_triggered,
		Qt::DirectConnection);

	/* ------------------- */

	connect(&toggleControlLayoutAction, &QAction::changed, this, &OBSBasic::ToggleVolControlLayout,
		Qt::DirectConnection);

	/* ------------------- */

	QMenu popup;
	popup.addAction(&unhideAllAction);
	popup.addSeparator();
	popup.addAction(&toggleControlLayoutAction);
	popup.addSeparator();
	popup.addAction(&advPropAction);
	popup.exec(QCursor::pos());
}

void OBSBasic::ToggleMixerLayout(bool vertical)
{
	/* the console mixer has a minimum size: 3 strips (+ the master) or 2 rows (+ the master row) */
	if (vertical) {
		/* down to 2/3 of the full height: the strips and the master zoom out as a whole */
		ui->stackedMixerArea->setMinimumSize(3 * (int)std::ceil(Console::kStripWidth * Console::kMinZoom),
						     (int)std::ceil(MasterStrip::kMinStripHeight * Console::kMinZoom));
		ui->stackedMixerArea->setCurrentIndex(1);
	} else {
		ui->stackedMixerArea->setMinimumSize(560, 2 * 46);
		ui->stackedMixerArea->setCurrentIndex(0);
	}
	/* master pinned at the right (strips) or at the bottom (rows) */
	if (mixerBodyLayout)
		mixerBodyLayout->setDirection(vertical ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
	if (mixerBodyLayout)
		Console::UpdateZoom(mixerBodyLayout->parentWidget(), vertical);
	if (masterStrip)
		masterStrip->SetOrientation(vertical ? Qt::Vertical : Qt::Horizontal);
	if (orientVert && orientHorz) {
		orientVert->setChecked(vertical);
		orientHorz->setChecked(!vertical);
	}
}

void OBSBasic::SetupConsoleMixer()
{
	QWidget *area = ui->stackedMixerArea;
	QBoxLayout *parentLayout = qobject_cast<QBoxLayout *>(area->parentWidget()->layout());
	if (!parentLayout || mixerBodyLayout)
		return;
	const int index = parentLayout->indexOf(area);

	/* SOLO lamp + orientation switch (strips | rows), on the right of the mixer's bottom
	 * toolbar (no header row of their own: no space lost above the strips) */
	auto *header = new QWidget;
	header->setObjectName("consoleMixerHeader");
	auto *hl = new QHBoxLayout(header);
	hl->setContentsMargins(6, 0, 6, 0);
	hl->setSpacing(6);
	/* headphone level: the monitoring device only, never the stream / recording */
	hl->addWidget(new MonitorVolume);
	hl->addSpacing(8);
	pflLamp = new QLabel("SOLO");
	pflLamp->setCursor(Qt::PointingHandCursor);
	pflLamp->installEventFilter(ConsoleBus::Get()); /* click: release every solo */
	pflLamp->setFont(Console::LabelFont(10, 700));
	pflLamp->setToolTip(QTStr("Console.PflTip"));
	hl->addWidget(pflLamp);
	auto makeSeg = [](const QString &glyph, const QString &tip) {
		auto *b = new QPushButton(glyph);
		b->setCheckable(true);
		b->setAutoDefault(false);
		b->setFixedSize(28, 18);
		b->setToolTip(tip);
		b->setFont(Console::LabelFont(12, 700));
		auto skin = [b] {
			b->setStyleSheet(
				Console::Desk()
					? QString("QPushButton { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #f4f4f1, "
					  "stop:1 #c9cbc8); color: #33373b; border: 1px solid #2a2d30; border-radius: 2px; "
					  "padding: 0; margin: 0; min-height: 0; max-height: 18px; } "
					  "QPushButton:checked { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, "
					  "stop:0 #f28b4f, stop:1 #c25a22); color: #1a0c04; }")
				: Console::Modern()
					? Console::WarmSheet(QString("QPushButton { background: #2a2b2f; color: #a3a6ad; border: 1px solid #0d0e10; "
						  "border-radius: 3px; padding: 0; margin: 0; min-height: 0; max-height: 18px; } "
						  "QPushButton:checked { background: %1; color: %2; }"))
						  .arg(Console::Accent().name(), Console::AccentInk().name())
					: QString("QPushButton { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #1a1d21, "
					  "stop:1 #2b3036); color: #8c939b; border: 1px solid #000; border-radius: 2px; "
					  "padding: 0; margin: 0; min-height: 0; max-height: 18px; } "
					  "QPushButton:checked { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, "
					  "stop:0 #f2efe6, stop:1 #bdb8ab); color: #121417; }"));
		};
		skin();
		QObject::connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, b, skin);
		return b;
	};
	orientVert = makeSeg(QString::fromUtf8("‖"), QTStr("Console.OrientVert"));
	orientHorz = makeSeg(QString::fromUtf8("═"), QTStr("Console.OrientHorz"));
	auto *seg = new QHBoxLayout;
	seg->setSpacing(0);
	seg->addWidget(orientVert);
	seg->addWidget(orientHorz);
	hl->addLayout(seg);
	auto pick = [this](bool vertical) {
		if (config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl") != vertical)
			ToggleVolControlLayout();
		else
			ToggleMixerLayout(vertical);
	};
	connect(orientVert, &QPushButton::clicked, this, [pick] { pick(true); });
	connect(orientHorz, &QPushButton::clicked, this, [pick] { pick(false); });

	auto updatePfl = [this] {
		if (!pflLamp)
			return;
		const bool on = obs_monitor_solo_active();
		const bool modern = Console::Modern(), desk = Console::Desk();
		pflLamp->setStyleSheet(Console::WarmSheet(on ? (modern ? "QLabel { color: #f2c94c; background: transparent; }"
						    : desk ? "QLabel { color: #f0822e; background: transparent; }"
							   : "QLabel { color: #f8ac3d; background: transparent; }")
					  : (modern ? "QLabel { color: #45474c; background: transparent; }"
						    : desk ? "QLabel { color: #5e5e5b; background: transparent; }"
							   : "QLabel { color: #4a3a20; background: transparent; }")));
	};
	connect(ConsoleBus::Get(), &ConsoleBus::SoloChanged, this, updatePfl);
	connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, this, updatePfl);
	updatePfl();

	/* body: strips/rows + master */
	auto *body = new QWidget;
	auto *bl = new QBoxLayout(QBoxLayout::LeftToRight, body);
	bl->setContentsMargins(0, 0, 0, 0);
	bl->setSpacing(0);
	parentLayout->removeWidget(area);
	bl->addWidget(area, 1);
	masterStrip = new MasterStrip;
	bl->addWidget(masterStrip);
	/* the strip is the MASTER bus: its meter, fader and MUTE are those of the tracks with
	 * Master send only (the others never pass through it) */
	masterStrip->SetBusProvider([] { return Track::Master(); });
	/* MASTER bus FX: the filters of the MASTER Bus Return (tracks with "Master send") */
	masterStrip->SetFxProvider([] {
		MasterStrip::FxState st;
		OBSSource m = Track::Master();
		if (!m)
			return st;
		for (OBSSource &f : Track::FxFilters(m)) {
			st.count++;
			const bool on = obs_source_enabled(f);
			st.on += on ? 1 : 0;
			st.names += QString(st.names.isEmpty() ? "" : "\n") + (on ? "\u25cf " : "\u25cb ") +
				    QT_UTF8(obs_source_get_name(f));
		}
		return st;
	});
	/* right-click: the output tracks the MASTER bus goes to (the tracks with Master send are
	 * recorded / streamed there, whatever their own 1-6 checks), and its FX */
	masterStrip->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(masterStrip, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
		OBSSource m = Track::EnsureMaster();
		if (!m)
			return;
		QMenu menu; /* no parent: nothing of this window is used after exec() */
		menu.addAction(QTStr("Console.MasterTracks"))->setEnabled(false); /* sections are unstyled */
		menu.addSeparator();
		const uint32_t mixers = obs_source_get_audio_mixers(m);
		OBSWeakSource wm = OBSGetWeakRef(m);
		for (int i = 0; i < 6; i++) {
			QAction *a = menu.addAction(QTStr("Console.MasterTrackN").arg(i + 1));
			a->setCheckable(true);
			a->setChecked(mixers & (1u << i));
			connect(a, &QAction::toggled, this, [this, wm, i](bool on) {
				OBSSourceAutoRelease s = OBSGetStrongRef(wm);
				if (!s)
					return;
				uint32_t mx = obs_source_get_audio_mixers(s);
				mx = on ? (mx | (1u << i)) : (mx & ~(1u << i));
				obs_source_set_audio_mixers(s, mx);
				SaveProject();
			});
		}
		menu.addSeparator();
		menu.addAction(QTStr("Console.MasterFxOpen"), this, [wm] {
			OBSSourceAutoRelease s = OBSGetStrongRef(wm);
			if (s)
				Track::OpenFx(s, nullptr, Track::FxFilters(s).empty());
		});
		menu.exec(masterStrip->mapToGlobal(pos));
	});
	/* MON: headphones = MASTER */
	masterStrip->SetMon(obs_get_monitor_master_only());
	connect(masterStrip, &MasterStrip::MonToggled, this, [](bool on) { Track::SetMonitorMasterMode(on); });
	connect(ConsoleBus::Get(), &ConsoleBus::MonitorMasterChanged, masterStrip,
		[this](bool on) { masterStrip->SetMon(on); });
	connect(masterStrip, &MasterStrip::FxClicked, this, [] {
		OBSSource m = Track::EnsureMaster();
		if (m)
			Track::OpenFx(m, nullptr, Track::FxFilters(m).empty());
	});
	mixerBodyLayout = bl;
	/* the mixer zoom follows the body's height (ConsoleBus watches its resizes) */
	body->setProperty("consoleVertical",
			  config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl"));
	body->installEventFilter(ConsoleBus::Get());

	auto *wrap = new QWidget;
	auto *wl = new QVBoxLayout(wrap);
	wl->setContentsMargins(0, 0, 0, 0);
	wl->setSpacing(0);
	wl->addWidget(body, 1);
	auto *gap = new QWidget;
	gap->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
	gap->setStyleSheet("background: transparent;");
	ui->mixerToolbar->addWidget(gap);
	ui->mixerToolbar->addWidget(header);
	parentLayout->insertWidget(index, wrap, 1);
}

void OBSBasic::ToggleVolControlLayout()
{
	bool vertical = !config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl");
	config_set_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl", vertical);
	ToggleMixerLayout(vertical);

	// We need to store it so we can delete current and then add
	// at the right order
	vector<OBSSource> sources;
	for (size_t i = 0; i != volumes.size(); i++)
		sources.emplace_back(volumes[i]->GetSource());

	ClearVolumeControls();

	for (const auto &source : sources)
		ActivateAudioSource(source);
}

void OBSBasic::on_actionMixerToolbarAdvAudio_triggered()
{
	on_actionAdvAudioProperties_triggered();
}

void OBSBasic::on_actionMixerToolbarMenu_triggered()
{
	QAction unhideAllAction(QTStr("UnhideAll"), this);
	connect(&unhideAllAction, &QAction::triggered, this, &OBSBasic::UnhideAllAudioControls, Qt::DirectConnection);

	QAction toggleControlLayoutAction(QTStr("VerticalLayout"), this);
	toggleControlLayoutAction.setCheckable(true);
	toggleControlLayoutAction.setChecked(
		config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl"));
	connect(&toggleControlLayoutAction, &QAction::changed, this, &OBSBasic::ToggleVolControlLayout,
		Qt::DirectConnection);

	QMenu popup;
	popup.addAction(&unhideAllAction);
	popup.addSeparator();
	popup.addAction(&toggleControlLayoutAction);
	popup.exec(QCursor::pos());
}

/* ------------------------------------------------------------------------------------------ */
/* Mixer order: kept per source (private setting "mixer_order", saved with the scene collection),
 * so strips stay where the user put them instead of being sorted by name. Sources that were never
 * placed go after the placed ones, by name. */

static long long MixerOrder(obs_source_t *source)
{
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	return obs_data_has_user_value(priv, "mixer_order") ? obs_data_get_int(priv, "mixer_order") : LLONG_MAX;
}

void OBSBasic::InsertVolControlOrdered(VolControl *vol)
{
	const long long order = MixerOrder(vol->GetSource());
	const QString name = vol->objectName();
	auto it = std::find_if(volumes.begin(), volumes.end(), [&](VolControl *other) {
		const long long o = MixerOrder(other->GetSource());
		if (order != o)
			return order < o;
		return name.localeAwareCompare(other->objectName()) < 0;
	});
	volumes.insert(it, vol);
}

OBSBasicFilters *OBSBasic::GetFiltersWindow()
{
	return filters;
}

void OBSBasic::RequestMixerRelayout()
{
	if (mixerRelayoutQueued)
		return;
	mixerRelayoutQueued = true;
	QTimer::singleShot(0, this, [this] {
		mixerRelayoutQueued = false;
		LayoutVolControls();
	});
}

/* Tracks in mixer order, except that the tracks of a bus (folder) follow right after it,
 * indented one level (folded away while the bus is folded). Numbered in that order. */
void OBSBasic::LayoutVolControls()
{
	const bool vertical = config_get_bool(App()->GetUserConfig(), "BasicWindow", "VerticalVolControl");

	std::map<obs_source_t *, VolControl *> bySource;
	for (VolControl *v : volumes)
		bySource[v->GetSource()] = v;
	std::map<VolControl *, VolControl *> parentOf;
	for (VolControl *v : volumes) {
		OBSSource p = Track::FolderParent(v->GetSource());
		auto it = p ? bySource.find(p.Get()) : bySource.end();
		if (it != bySource.end() && it->second != v)
			parentOf[v] = it->second;
	}
	/* never loop (A in B, B in A): drop the link that closes a circle */
	for (VolControl *v : volumes) {
		std::set<VolControl *> seen{v};
		VolControl *cur = v;
		while (parentOf.count(cur)) {
			cur = parentOf[cur];
			if (!seen.insert(cur).second) {
				if (cur == v) /* v is on the circle: cut its own link */
					parentOf.erase(v);
				break;
			}
		}
	}
	std::map<VolControl *, std::vector<VolControl *>> children;
	for (VolControl *v : volumes)
		if (parentOf.count(v))
			children[parentOf[v]].push_back(v);

	int number = 1;
	std::function<void(VolControl *, int, bool, const QColor &, bool)> place =
		[&](VolControl *v, int depth, bool hidden, const QColor &folderColor, bool last) {
			const auto &kids = children[v];
			const bool collapsed = !kids.empty() && Track::Collapsed(v->GetSource());
			QColor own = Track::Color(v->GetSource());
			QColor fc = depth > 0 ? folderColor : QColor();
			if (!kids.empty() && depth == 0)
				fc = own.isValid() ? own : QColor(0xf8, 0xac, 0x3d);
			v->SetTrackInfo(number++, depth, fc, (int)kids.size(), collapsed, last);
			if (vertical)
				ui->vVolControlLayout->addWidget(v);
			else
				ui->hVolControlLayout->addWidget(v);
			v->setVisible(!hidden);
			const QColor kidColor = own.isValid() ? own : (fc.isValid() ? fc : QColor(0xf8, 0xac, 0x3d));
			for (size_t i = 0; i < kids.size(); i++)
				place(kids[i], depth + 1, hidden || collapsed, kidColor, i + 1 == kids.size());
		};
	for (VolControl *v : volumes)
		if (!parentOf.count(v))
			place(v, 0, false, QColor(), false);
}

void OBSBasic::StoreMixerOrder()
{
	/* Sources that are placed but not shown right now (hidden, inactive) keep their place
	 * relative to the others: merge them back in at their old index, then number everything. */
	std::vector<OBSSource> order; /* strong refs: enum_sources releases its own */
	for (VolControl *v : volumes)
		order.push_back(v->GetSource());

	std::vector<std::pair<long long, OBSSource>> others;
	auto collect = [](void *param, obs_source_t *src) {
		auto *ctx = static_cast<std::pair<std::vector<OBSSource> *,
						  std::vector<std::pair<long long, OBSSource>> *> *>(param);
		if (std::find(ctx->first->begin(), ctx->first->end(), src) != ctx->first->end())
			return true;
		OBSDataAutoRelease priv = obs_source_get_private_settings(src);
		if (obs_data_has_user_value(priv, "mixer_order"))
			ctx->second->emplace_back(obs_data_get_int(priv, "mixer_order"), OBSSource(src));
		return true;
	};
	std::pair<std::vector<OBSSource> *, std::vector<std::pair<long long, OBSSource>> *> ctx{&order,
													  &others};
	obs_enum_sources(collect, &ctx);
	std::sort(others.begin(), others.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	for (auto &[pos, src] : others) {
		const size_t at = (size_t)std::clamp<long long>(pos, 0, (long long)order.size());
		order.insert(order.begin() + at, src);
	}

	for (size_t i = 0; i < order.size(); i++) {
		OBSDataAutoRelease priv = obs_source_get_private_settings(order[i]);
		obs_data_set_int(priv, "mixer_order", (long long)i);
	}
	SaveProject();
}

void OBSBasic::MoveVolControl(OBSSource source, VolControl *target, bool after)
{
	auto from =
		std::find_if(volumes.begin(), volumes.end(), [&](VolControl *v) { return v->GetSource() == source; });
	if (from == volumes.end() || *from == target)
		return;
	VolControl *moving = *from;
	volumes.erase(from);
	auto to = std::find(volumes.begin(), volumes.end(), target);
	if (to == volumes.end())
		volumes.push_back(moving);
	else
		volumes.insert(after ? to + 1 : to, moving);
	LayoutVolControls();
	StoreMixerOrder();
}

/* menu bar first: when the window is narrow, the corner gives way (title, then the LANG
 * label, then the LANG switch) so every menu stays visible */
namespace {
class MenuFit : public QObject {
public:
	MenuFit(QMenuBar *bar, QWidget *corner, QList<QWidget *> dropOrder)
		: QObject(bar),
		  bar(bar),
		  corner(corner),
		  drop(std::move(dropOrder))
	{
		bar->installEventFilter(this);
	}
	void Fit()
	{
		/* width of all menus as the menu bar lays them out */
		int menus = 0;
		const QFontMetrics fm(bar->font());
		int pad = 20;
		const QList<QAction *> acts = bar->actions();
		for (QAction *a : acts) {
			if (!a->isVisible())
				continue;
			QString t = a->text();
			t.remove('&');
			const QRect g = bar->actionGeometry(a);
			if (g.isValid() && g.width() > 0) {
				pad = std::max(8, g.width() - fm.horizontalAdvance(t));
				break;
			}
		}
		for (QAction *a : acts) {
			if (!a->isVisible())
				continue;
			QString t = a->text();
			t.remove('&');
			menus += fm.horizontalAdvance(t) + pad;
		}
		/* still too narrow for the menus alone: tighter menu items (9 px -> 3 px a side) */
		const int nMenus = (int)std::count_if(acts.begin(), acts.end(), [](QAction *a) { return a->isVisible(); });
		if (!compact && menus > bar->width() - 12) {
			compact = true;
			bar->setStyleSheet("QMenuBar::item { padding: 5px 3px; }");
			menus -= nMenus * 12;
		} else if (compact && menus + nMenus * 12 <= bar->width() - 12 - 40) {
			/* (measured with the compact padding; 40 px hysteresis) */
			compact = false;
			bar->setStyleSheet(QString());
			menus += nMenus * 12;
		}
		const int room = bar->width() - menus - 12;
		for (QWidget *w : drop)
			w->setVisible(true);
		auto need = [this] {
			corner->layout()->invalidate();
			return corner->layout()->sizeHint().width();
		};
		for (QWidget *w : drop) {
			if (need() <= room)
				break;
			w->setVisible(false);
		}
		corner->setFixedWidth(std::max(0, std::min(need(), std::max(0, room))));
		corner->setVisible(corner->width() > 0);
		/* no bar->adjustSize(): the main window sizes the menu bar, and resizing it here
		 * made the window resize it back - a resize -> Fit -> resize loop that repainted
		 * the whole window hundreds of times a second */
		/* let the menu bar place its items and the corner again at its current size (the
		 * filter ignores this resize: it is our own) */
		QResizeEvent re(bar->size(), bar->size());
		selfResize = true;
		QCoreApplication::sendEvent(bar, &re);
		selfResize = false;
	}

protected:
	bool eventFilter(QObject *, QEvent *e) override
	{
		/* any resize but the one Fit() sends: a new width, a new font / style height, or the
		 * same-size resize UpdateTitleBar() posts when the title text changes */
		if (e->type() == QEvent::Resize && !pending && !selfResize) {
			pending = true;
			QTimer::singleShot(0, this, [this] {
				pending = false;
				Fit();
			});
		}
		return false;
	}

private:
	QMenuBar *bar;
	QWidget *corner;
	QList<QWidget *> drop;
	bool pending = false;
	bool selfResize = false;
	bool compact = false;
};
} // namespace

void OBSBasic::SetupConsoleChrome()
{
	const QString mode = Console::LangMode();

	/* View > console look: the three StudioPulse themes in one click (they sit under "Style" in
	 * Settings > Appearance, where they are easy to miss); applied at once and saved */
	{
		ui->viewMenu->addSeparator();
		QMenu *skinMenu = ui->viewMenu->addMenu(QTStr("Console.SkinMenu"));
		auto *group = new QActionGroup(skinMenu);
		group->setExclusive(true);
		for (const char *id : {"com.studiopulse.Vintage", "com.studiopulse.Modern", "com.studiopulse.Desk", "com.studiopulse.Burgundy"}) {
			const OBSTheme *theme = App()->GetTheme(QString::fromUtf8(id));
			if (!theme)
				continue;
			QAction *a = skinMenu->addAction(theme->name);
			a->setCheckable(true);
			a->setData(QString::fromUtf8(id));
			group->addAction(a);
			connect(a, &QAction::triggered, this, [id] {
				if (!App()->SetTheme(QString::fromUtf8(id)))
					return;
				config_t *cfg = App()->GetUserConfig();
				config_set_string(cfg, "Appearance", "Theme", id);
				config_save_safe(cfg, "tmp", nullptr);
			});
		}
		connect(skinMenu, &QMenu::aboutToShow, skinMenu, [skinMenu] {
			const OBSTheme *cur = App()->GetTheme();
			for (QAction *a : skinMenu->actions())
				a->setChecked(cur && a->data().toString() == cur->id);
		});
	}

	/* menu bar, right: LANG switch and the console title */
	auto *corner = new QWidget;
	auto *cl = new QHBoxLayout(corner);
	cl->setContentsMargins(6, 0, 10, 0);
	cl->setSpacing(8);
	auto *langLabel = new QLabel(mode == "ko" ? QTStr("Console.LangLabel.Ko") : QString("LANG"));
	langLabel->setFont(Console::LabelFont(12, 700));
	auto *lang = new LangSwitch;
	auto *sep = new QFrame;
	sep->setFixedSize(2, 18);
	consoleTitle = new QLabel;
	consoleTitle->setFont(Console::LabelFont(13, 600));
	/* engraved on the aluminium menu bar (vintage) / light on the dark one (modern) */
	auto skinCorner = [langLabel, sep, title = consoleTitle.data(), lang] {
		/* the modern and desk themes have a dark menu bar */
		const bool modern = Console::Modern() || Console::Desk();
		langLabel->setStyleSheet(Console::WarmSheet(modern ? "QLabel { color: #a3a6ad; background: transparent; }"
								   : "QLabel { color: #2a3036; background: transparent; }"));
		sep->setStyleSheet(Console::WarmSheet(modern ? "QFrame { background: #36383d; border: none; }"
						     : "QFrame { background: rgba(0,0,0,0.25); border-right: 1px solid "
						       "rgba(255,255,255,0.5); }"));
		title->setStyleSheet(Console::WarmSheet(modern ? "QLabel { color: #6e727a; background: transparent; }"
							       : "QLabel { color: #4a5056; background: transparent; }"));
		lang->update();
	};
	skinCorner();
	connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, corner, skinCorner);
	connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, this, [this] { UpdateTitleBar(); });
	cl->addWidget(langLabel);
	cl->addWidget(lang);
	cl->addWidget(sep);
	cl->addWidget(consoleTitle);
	ui->menubar->setCornerWidget(corner, Qt::TopRightCorner);
	corner->show();
	ui->menubar->adjustSize();
	UpdateTitleBar();
	/* title first (with its separator), then the LANG label, then the switch */
	auto *fit = new MenuFit(ui->menubar, corner, {consoleTitle, sep, langLabel, lang});
	QTimer::singleShot(0, fit, [fit] { fit->Fit(); });

	connect(lang, &LangSwitch::Picked, this, [this, lang](int i) {
		static const char *modes[] = {"ko", "en", "mix"};
		/* OBS loads its texts at start: the choice is saved only when restarting now */
		QMessageBox::StandardButton b =
			OBSMessageBox::question(this, QTStr("Restart"), QTStr("Console.LangRestart"));
		if (b != QMessageBox::Yes) {
			const QString m = Console::LangMode();
			lang->SetIndex(m == "ko" ? 0 : m == "en" ? 1 : 2);
			return;
		}
		config_t *cfg = App()->GetUserConfig();
		config_set_string(cfg, "StudioPulse", "LangMode", modes[i]);
		config_set_string(cfg, "General", "Language", i == 1 ? "en-US" : "ko-KR");
		config_save_safe(cfg, "tmp", nullptr);
		restart = true;
		close();
	});

	/* panel plates in English for EN and MIX */
	if (mode != "ko") {
		struct {
			QDockWidget *dock;
			const char *title;
		} plates[] = {{ui->scenesDock, "SCENES"},
			      {ui->sourcesDock, "SOURCES"},
			      {ui->mixerDock, "AUDIO MIXER"},
			      {ui->transitionsDock, "TRANSITIONS"},
			      {controlsDock, "CONTROLS"}};
		for (auto &pl : plates)
			if (pl.dock)
				pl.dock->setWindowTitle(pl.title);
	}

	/* status bar keys: LIVE / REC before the timers */
	if (auto *sb = qobject_cast<OBSBasicStatusBar *>(statusBar()))
		sb->AddConsoleKeys(Console::Engrave("Console.Live"), Console::Engrave("Console.Rec"));

	/* walnut cheeks on both sides of the console (shown with the vintage theme only) */
	new CheekFrame(this);
}
