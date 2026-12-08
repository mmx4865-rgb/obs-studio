#include "VolControl.hpp"
#include "VolumeMeter.hpp"
#include "ConsoleWidgets.hpp"
#include "OBSBasic.hpp"
#include "TrackMixer.hpp"

#include <components/MuteCheckBox.hpp>
#include <components/OBSSourceLabel.hpp>
#include <components/VolumeSlider.hpp>

#include <cstring>
#include <functional>
#include <string>

#include <QApplication>
#include <QDrag>
#include <QFontMetrics>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QLinearGradient>
#include <QPointer>
#include <QSvgRenderer>
#include <QTimer>

#include <cmath>

#ifdef _WIN32
#include <utility/platform.hpp>
#endif

static const char *VOL_MIME = "application/x-obs-volcontrol";

/* Headphone icon, drawn in the palette's text colour so it fits light and dark themes. */
static QIcon headphone_icon(const QColor &color, bool slashed)
{
	QString svg = QString("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
			      "stroke='%1' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
			      "<path d='M3 18v-6a9 9 0 0 1 18 0v6'/>"
			      "<path d='M21 19a2 2 0 0 1-2 2h-1a2 2 0 0 1-2-2v-3a2 2 0 0 1 2-2h3z'/>"
			      "<path d='M3 19a2 2 0 0 0 2 2h1a2 2 0 0 0 2-2v-3a2 2 0 0 0-2-2H3z'/>%2</svg>")
			      .arg(color.name(), slashed ? "<path d='M2 2l20 20'/>" : "");
	QSvgRenderer r(svg.toUtf8());
	QIcon icon;
	for (int size : {16, 32, 48}) {
		QPixmap pm(size, size);
		pm.fill(Qt::transparent);
		QPainter p(&pm);
		r.render(&p);
		icon.addPixmap(pm);
	}
	return icon;
}

/* Peak readout: painted here, as the console keys are, so no platform button style (Windows
 * draws push buttons its own way) can hide or clip the text. Click = reset. */
class PeakReadout : public QWidget {
public:
	std::function<void()> clicked;
	explicit PeakReadout(QWidget *parent = nullptr) : QWidget(parent)
	{
		setCursor(Qt::PointingHandCursor);
		setFocusPolicy(Qt::NoFocus);
		setAttribute(Qt::WA_TranslucentBackground);
	}
	void set(const QString &t, const QColor &c, const QFont &f)
	{
		if (t == text && c == color && f == font_)
			return;
		text = t;
		color = c;
		font_ = f;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter p(this);
		p.setRenderHint(QPainter::TextAntialiasing);
		p.setFont(font_);
		p.setPen(color);
		p.drawText(rect(), Qt::AlignCenter, text);
	}
	void mousePressEvent(QMouseEvent *e) override
	{
		if (e->button() == Qt::LeftButton && clicked)
			clicked();
		e->accept();
	}

private:
	QString text;
	QColor color;
	QFont font_;
};

#include "moc_VolControl.cpp"

static inline Qt::CheckState GetCheckState(bool muted, bool unassigned)
{
	if (muted)
		return Qt::Checked;
	else if (unassigned)
		return Qt::PartiallyChecked;
	else
		return Qt::Unchecked;
}

static inline bool IsSourceUnassigned(obs_source_t *source)
{
	uint32_t mixes = (obs_source_get_audio_mixers(source) & ((1 << MAX_AUDIO_MIXES) - 1));
	obs_monitoring_type mt = obs_source_get_monitoring_type(source);

	return mixes == 0 && mt != OBS_MONITORING_TYPE_MONITOR_ONLY;
}

static void ShowUnassignedWarning(const char *name)
{
	auto msgBox = [=]() {
		QMessageBox msgbox(App()->GetMainWindow());
		msgbox.setWindowTitle(QTStr("VolControl.UnassignedWarning.Title"));
		msgbox.setText(QTStr("VolControl.UnassignedWarning.Text").arg(name));
		msgbox.setIcon(QMessageBox::Icon::Information);
		msgbox.addButton(QMessageBox::Ok);

		QCheckBox *cb = new QCheckBox(QTStr("DoNotShowAgain"));
		msgbox.setCheckBox(cb);

		msgbox.exec();

		if (cb->isChecked()) {
			config_set_bool(App()->GetUserConfig(), "General", "WarnedAboutUnassignedSources", true);
			config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
		}
	};

	QMetaObject::invokeMethod(App(), "Exec", Qt::QueuedConnection, Q_ARG(VoidFunc, msgBox));
}

void VolControl::OBSVolumeChanged(void *data, float db)
{
	Q_UNUSED(db);
	VolControl *volControl = static_cast<VolControl *>(data);

	QMetaObject::invokeMethod(volControl, "VolumeChanged");
}

void VolControl::OBSVolumeLevel(void *data, const float magnitude[MAX_AUDIO_CHANNELS],
				const float peak[MAX_AUDIO_CHANNELS], const float inputPeak[MAX_AUDIO_CHANNELS])
{
	VolControl *volControl = static_cast<VolControl *>(data);

	volControl->volMeter->setLevels(magnitude, peak, inputPeak);
}

void VolControl::OBSVolumeMuted(void *data, calldata_t *calldata)
{
	VolControl *volControl = static_cast<VolControl *>(data);
	bool muted = calldata_bool(calldata, "muted");

	QMetaObject::invokeMethod(volControl, "VolumeMuted", Q_ARG(bool, muted));
}

void VolControl::VolumeChanged()
{
	slider->blockSignals(true);
	/* console fader: position on the console fader law */
	slider->setValue((int)std::round(Console::DbToPos(obs_fader_get_db(obs_fader)) * FADER_PRECISION));
	slider->blockSignals(false);

	updateText();
}

void VolControl::VolumeMuted(bool muted)
{
	bool unassigned = IsSourceUnassigned(source);

	auto newState = GetCheckState(muted, unassigned);
	if (mute->checkState() != newState)
		mute->setCheckState(newState);

	volMeter->muted = muted || unassigned;
	if (muteKey)
		muteKey->setChecked(muted);
	updateText();
}

void VolControl::OBSMixersOrMonitoringChanged(void *data, calldata_t *)
{

	VolControl *volControl = static_cast<VolControl *>(data);
	QMetaObject::invokeMethod(volControl, "MixersOrMonitoringChanged", Qt::QueuedConnection);
}

void VolControl::MixersOrMonitoringChanged()
{
	UpdateMonitorButton();
	bool muted = obs_source_muted(source);
	bool unassigned = IsSourceUnassigned(source);

	auto newState = GetCheckState(muted, unassigned);
	if (mute->checkState() != newState)
		mute->setCheckState(newState);

	volMeter->muted = muted || unassigned;
}

void VolControl::SetMuted(bool)
{
	bool checked = mute->checkState() == Qt::Checked;
	bool prev = obs_source_muted(source);
	obs_source_set_muted(source, checked);
	bool unassigned = IsSourceUnassigned(source);

	if (!checked && unassigned) {
		mute->setCheckState(Qt::PartiallyChecked);
		/* Show notice about the source no being assigned to any tracks */
		bool has_shown_warning =
			config_get_bool(App()->GetUserConfig(), "General", "WarnedAboutUnassignedSources");
		if (!has_shown_warning)
			ShowUnassignedWarning(obs_source_get_name(source));
	}

	auto undo_redo = [](const std::string &uuid, bool val) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		obs_source_set_muted(source, val);
	};

	QString text = QTStr(checked ? "Undo.Volume.Mute" : "Undo.Volume.Unmute");

	const char *name = obs_source_get_name(source);
	const char *uuid = obs_source_get_uuid(source);
	OBSBasic::Get()->undo_s.add_action(text.arg(name), std::bind(undo_redo, std::placeholders::_1, prev),
					   std::bind(undo_redo, std::placeholders::_1, checked), uuid, uuid);
}

void VolControl::SliderChanged(int vol)
{
	float prev = obs_source_get_volume(source);

	const double db = Console::PosToDb(double(vol) / FADER_PRECISION);
	if (db > 0.0) /* above 0 dB (up to +12, as on a DAW fader): the OBS fader stops at 0 dB */
		obs_source_set_volume(source, (float)std::pow(10.0, db / 20.0));
	else
		obs_fader_set_db(obs_fader, (float)db);
	updateText();

	auto undo_redo = [](const std::string &uuid, float val) {
		OBSSourceAutoRelease source = obs_get_source_by_uuid(uuid.c_str());
		obs_source_set_volume(source, val);
	};

	float val = obs_source_get_volume(source);
	const char *name = obs_source_get_name(source);
	const char *uuid = obs_source_get_uuid(source);
	OBSBasic::Get()->undo_s.add_action(QTStr("Undo.Volume.Change").arg(name),
					   std::bind(undo_redo, std::placeholders::_1, prev),
					   std::bind(undo_redo, std::placeholders::_1, val), uuid, uuid, true);
}

void VolControl::updateText()
{
	const float db = obs_fader_get_db(obs_fader);
	bool muted = obs_source_muted(source);
	/* console readout: "-3.0" / "-∞", red MUTE while muted */
	volLabel->setText(muted ? QString("MUTE") : Console::FormatDb(db));
	const int look = (muted ? 1 : 0) | (Console::Modern() ? 2 : 0) | (Console::Desk() ? 4 : 0) | (Console::Burgundy() ? 8 : 0);
	if (volLabel->property("look").toInt() != look + 1) {
		volLabel->setProperty("look", look + 1);
		/* one sheet with the colours of the look and the size (the theme sets label fonts) */
		const QString size = volFontPx > 0 ? QString(" font-size: %1px; padding: 0 %2px;").arg(volFontPx).arg(volPadPx)
						   : QString(" padding: 0px;");
		QString bg, fg, border, radius;
		if (Console::Desk()) {
			bg = "#0e1510", fg = muted ? "#ff4a3d" : "#7be07b", border = "#141413", radius = "1px";
		} else if (Console::Modern()) {
			bg = "#141518", fg = muted ? "#ff5252" : "#e4e5e8", border = "#0d0e10", radius = "3px";
		} else {
			bg = "#0b0705", fg = muted ? "#f1453b" : "#f8ac3d", border = "#000000", radius = "2px";
		}
		volLabel->setStyleSheet(Console::WarmSheet(
			QString("QLabel { background: %1; color: %2; border: 1px solid %3; border-radius: %4;%5 }")
				.arg(bg, fg, border, radius, size)));
	}

	const char *accTextLookup = muted ? "VolControl.SliderMuted" : "VolControl.SliderUnmuted";

	QString sourceName = obs_source_get_name(source);
	QString accText = QTStr(accTextLookup).arg(sourceName);

	slider->setAccessibleName(accText);
}

void VolControl::EmitConfigClicked()
{
	emit ConfigClicked();
}

void VolControl::SetMeterDecayRate(qreal q)
{
	volMeter->setPeakDecayRate(q);
}

void VolControl::setPeakMeterType(enum obs_peak_meter_type peakMeterType)
{
	volMeter->setPeakMeterType(peakMeterType);
}

VolControl::VolControl(OBSSource source_, bool showConfig, bool vertical)
	: source(std::move(source_)),
	  levelTotal(0.0f),
	  levelCount(0.0f),
	  obs_fader(obs_fader_create(OBS_FADER_LOG)),
	  obs_volmeter(obs_volmeter_create(OBS_FADER_LOG)),
	  vertical(vertical),
	  contextMenu(nullptr)
{
	nameLabel = new TapeLabel(source);
	volLabel = new QLabel();
	mute = new MuteCheckBox(this); /* parented: not in a layout, deleted with the strip */
	mute->setVisible(false); /* state holder; the console MUTE key is the control */

	volLabel->setObjectName("volLabel");
	volLabel->setAlignment(Qt::AlignCenter);
	volLabel->setFont(Console::MonoFont(11.5, 500));

	QString sourceName = obs_source_get_name(source);
	setObjectName(sourceName);

	if (showConfig) {
		/* the console strip has no room for it: right-click opens the same menu */
		config = new QPushButton(this);
		config->setVisible(false);
		connect(config, &QAbstractButton::clicked, this, &VolControl::EmitConfigClicked);
	}

	/* console keys: MUTE (red), SOLO (amber, PFL), MON (green, monitoring on/off) */
	muteKey = new LampKey(LampKey::Mute, "M", this);
	soloKey = new LampKey(LampKey::Solo, "S", this);
	auto *monKey = new LampKey(LampKey::Mon, Console::Engrave("Console.Mon"), this);
	monitor = monKey;
	muteKey->setAccessibleName(QTStr("VolControl.Mute").arg(sourceName));
	muteKey->setToolTip(QTStr("VolControl.Mute").arg(sourceName));
	soloKey->setAccessibleName(QTStr("Console.SoloTip").arg(sourceName));
	soloKey->setToolTip(QTStr("Console.SoloTip").arg(sourceName));
	monitor->setAccessibleName(QTStr("VolControl.Monitor").arg(sourceName));
	connect(muteKey, &QPushButton::clicked, this, &VolControl::MuteKeyClicked);
	connect(soloKey, &QPushButton::clicked, this, &VolControl::SoloKeyClicked);
	connect(ConsoleBus::Get(), &ConsoleBus::SoloChanged, this,
		[this] { soloKey->setChecked(obs_source_get_monitor_solo(source)); });
	connect(monitor, &QPushButton::clicked, this, &VolControl::MonitorClicked);
	monitor->setEnabled(obs_audio_monitoring_available());
	routeKey = new LampKey(LampKey::Route, Console::Engrave("Track.RouteKey"), this);
	routeKey->setToolTip(QTStr("Track.RouteTip").arg(sourceName));
	routeKey->setAccessibleName(QTStr("Track.RouteTip").arg(sourceName));
	connect(routeKey, &QPushButton::clicked, this, [this] {
		UpdateRouteKey(); /* the key is a lamp, not a toggle */
		TrackRouteDialog::Open(source, OBSBasic::Get());
	});
	fxBox = new TrackFxBox(source, vertical, this);
	folderKey = new QPushButton(this);
	folderKey->setAutoDefault(false);
	folderKey->setFocusPolicy(Qt::TabFocus);
	folderKey->setCursor(Qt::PointingHandCursor);
	folderKey->setVisible(false);
	folderKey->setStyleSheet("QPushButton { background: transparent; color: #f8ac3d; border: none; padding: 0; "
				 "margin: 0; min-height: 0; }");
	connect(folderKey, &QPushButton::clicked, this, [this] { emit FolderToggled(source); });
	soloKey->setEnabled(obs_audio_monitoring_available());
	soloKey->setChecked(obs_source_get_monitor_solo(source));

	numberLabel = new QLabel("--");
	numberLabel->setFont(Console::LabelFont(12, 700));
	numberLabel->setStyleSheet(
		QString("QLabel { color: %1; background: transparent; }").arg(Console::StripInk().name()));
	numberLabel->setToolTip(QTStr("Track.NumberTip"));
	numberLabel->setAlignment(Qt::AlignCenter);
	/* mono input badge (M1 / M2 / M+), shown when the track's input is not stereo */
	inputBadge = new QLabel;
	inputBadge->setAlignment(Qt::AlignCenter);
	inputBadge->setStyleSheet("QLabel { color: #f8ac3d; background: transparent; }");
	inputBadge->setVisible(false);
	inputBadge->setTextFormat(Qt::RichText);
	inputBadge->setTextInteractionFlags(Qt::LinksAccessibleByMouse);
	inputBadge->setOpenExternalLinks(false);
	connect(inputBadge, &QLabel::linkActivated, this, &VolControl::InputBadgeLink);
	/* peak readout above the meter (vertical) / before the readout (horizontal), as in a DAW */
	peakKey = new PeakReadout;
	peakKey->setToolTip(QTStr("Track.PeakTip"));
	peakKey->clicked = [this] {
		if (volMeter)
			volMeter->resetMaxPeak();
		UpdatePeakReadout(true);
	};

	setAcceptDrops(true);

	QVBoxLayout *mainLayout = new QVBoxLayout;
	mainLayout->setContentsMargins(0, 0, 0, 0);
	mainLayout->setSpacing(0);

	if (vertical) {
		/* kStripWidth strip: tape, [scale | meter | fader], readout, MUTE SOLO, MON, sends, number */
		volMeter = new VolumeMeter(nullptr, obs_volmeter, true);
		volMeter->setConsoleStyle(true);
		volMeter->setFixedWidth(12);
		volMeter->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
		slider = new ConsoleFader(obs_fader, Qt::Vertical);
		auto *scale = new ConsoleScale(Qt::Vertical);
		scaleWidget = scale;

		mainLayout->addWidget(nameLabel, 0, Qt::AlignHCenter);
		mainLayout->addWidget(fxBox, 0, Qt::AlignHCenter);
		mainLayout->addWidget(peakKey, 0, Qt::AlignHCenter);

		auto *zone = new QHBoxLayout;
		zoneLayout = zone;
		zone->setSpacing(2);
		zone->addStretch(1);
		zone->addWidget(scale);
		/* the meter runs between the fader's track insets so levels line up with the scale */
		auto *meterBox = new QVBoxLayout;
		meterBoxLayout = meterBox; /* inset set in ApplyZoom (TrackPad) */
		meterBox->addWidget(volMeter);
		zone->addLayout(meterBox);
		zone->addWidget(slider);
		zone->addStretch(1);
		zoneWidget = new QWidget;
		zoneWidget->setLayout(zone);
		mainLayout->addWidget(zoneWidget, 1);

		mainLayout->addWidget(volLabel, 0, Qt::AlignHCenter);
		auto *keys = new QHBoxLayout;
		keysLayout = keys;
		keys->setContentsMargins(0, 0, 0, 0);
		keys->addStretch(1);
		keys->addWidget(muteKey);
		keys->addWidget(soloKey);
		keys->addStretch(1);
		mainLayout->addLayout(keys);
		auto *keys2 = new QHBoxLayout;
		keys2Layout = keys2;
		keys2->setContentsMargins(0, 0, 0, 0);
		keys2->addStretch(1);
		keys2->addWidget(monitor);
		keys2->addWidget(routeKey);
		keys2->addStretch(1);
		mainLayout->addLayout(keys2);

		busBox = new QWidget(this);
		auto *busLayout = new QVBoxLayout(busBox);
		busLayout->setContentsMargins(2, 0, 2, 0);
		busLayout->setSpacing(2);
		mainLayout->addWidget(busBox);
		/* track number (and the fold key of a bus) at the foot of the strip */
		auto *foot = new QHBoxLayout;
		foot->setContentsMargins(0, 0, 0, 0);
		foot->setSpacing(2);
		foot->addStretch(1);
		foot->addWidget(folderKey);
		foot->addWidget(numberLabel);
		foot->addWidget(inputBadge);
		foot->addStretch(1);
		mainLayout->addLayout(foot);

		volMeter->setFocusProxy(slider);
		stripLayout = mainLayout;
		ApplyZoom();
		connect(ConsoleBus::Get(), &ConsoleBus::ZoomChanged, this, &VolControl::ApplyZoom);

	} else {
		/* 46 px row: number · tape · [meter / fader / scale] · readout · MUTE SOLO MON · sends */
		volMeter = new VolumeMeter(nullptr, obs_volmeter, false);
		volMeter->setConsoleStyle(true);
		volMeter->setFixedHeight(9);
		volMeter->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
		slider = new ConsoleFader(obs_fader, Qt::Horizontal);
		auto *scale = new ConsoleScale(Qt::Horizontal);

		nameLabel->setFixedSize(118, 22);
		nameLabel->SetAlignLeft(true);
		numberLabel->setFixedWidth(22);
		volLabel->setFixedSize(58, 20);
		muteKey->setFixedSize(40, 22);
		soloKey->setFixedSize(40, 22);
		monitor->setFixedSize(40, 22);
		routeKey->setFixedSize(46, 22);
		folderKey->setFixedSize(14, 22);
		folderKey->setFont(Console::LabelFont(12, 700));

		auto *row = new QHBoxLayout;
		rowLayout = row;
		row->setContentsMargins(10, 2, 10, 2);
		row->setSpacing(10);
		auto *numCol = new QHBoxLayout;
		numCol->setSpacing(0);
		numCol->addWidget(folderKey);
		numCol->addWidget(numberLabel);
		numCol->addWidget(inputBadge);
		row->addLayout(numCol);
		auto *nameCol = new QVBoxLayout;
		nameCol->setContentsMargins(0, 0, 0, 0);
		nameCol->setSpacing(0);
		nameCol->addWidget(nameLabel);
		row->addLayout(nameCol);
		row->addWidget(fxBox);

		auto *track = new QVBoxLayout;
		track->setContentsMargins(0, 0, 0, 0);
		track->setSpacing(0);
		auto *meterBox = new QHBoxLayout;
		const int kp = Console::TrackPad(Qt::Horizontal);
		meterBox->setContentsMargins(kp, 0, kp, 0);
		meterBox->addWidget(volMeter);
		track->addLayout(meterBox);
		track->addWidget(slider);
		track->addWidget(scale);
		auto *trackWidget = new QWidget;
		trackWidget->setLayout(track);
		trackWidget->setMinimumWidth(160);
		row->addWidget(trackWidget, 1);

		peakKey->setFixedSize(44, 20);
		row->addWidget(peakKey);
		row->addWidget(volLabel);
		auto *keys = new QHBoxLayout;
		keys->setContentsMargins(0, 0, 0, 0);
		keys->setSpacing(4);
		keys->addWidget(muteKey);
		keys->addWidget(soloKey);
		keys->addWidget(monitor);
		keys->addWidget(routeKey);
		row->addLayout(keys);

		busBox = new QWidget(this);
		auto *busLayout = new QHBoxLayout(busBox);
		busLayout->setContentsMargins(0, 0, 0, 0);
		busLayout->setSpacing(4);
		row->addWidget(busBox);

		mainLayout->addLayout(row);
		volMeter->setFocusProxy(slider);
	}

	setLayout(mainLayout);

	nameLabel->setText(sourceName);
	connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, this, &VolControl::ApplySkin);
	if (Console::Modern() || Console::Desk())
		ApplySkin();

	slider->setMinimum(0);
	slider->setMaximum(int(FADER_PRECISION));

	bool muted = obs_source_muted(source);
	bool unassigned = IsSourceUnassigned(source);
	mute->setCheckState(GetCheckState(muted, unassigned));
	muteKey->setChecked(muted);
	volMeter->muted = muted || unassigned;
	mute->setAccessibleName(QTStr("VolControl.Mute").arg(sourceName));
	obs_fader_add_callback(obs_fader, OBSVolumeChanged, this);
	obs_volmeter_add_callback(obs_volmeter, OBSVolumeLevel, this);

	sigs.emplace_back(obs_source_get_signal_handler(source), "mute", OBSVolumeMuted, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "audio_mixers", OBSMixersOrMonitoringChanged, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "audio_monitoring", OBSMixersOrMonitoringChanged,
			  this);
	/* a soloed source that leaves the mix (scene switch, removal) drops its solo, so it can never
	 * keep the stream muted with no SOLO key left to release it */
	auto dropSolo = [](void *, calldata_t *cd) {
		obs_source_t *s = (obs_source_t *)calldata_ptr(cd, "source");
		if (s && obs_source_get_monitor_solo(s)) {
			blog(LOG_INFO, "[console] '%s' left the mix: solo released", obs_source_get_name(s));
			obs_source_set_monitor_solo(s, false);
			QMetaObject::invokeMethod(ConsoleBus::Get(), "SoloChanged", Qt::QueuedConnection);
		}
	};
	sigs.emplace_back(obs_source_get_signal_handler(source), "deactivate", dropSolo, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "remove", dropSolo, this);
	sigs.emplace_back(
		obs_source_get_signal_handler(source), "input_channels",
		[](void *data, calldata_t *) {
			QMetaObject::invokeMethod(static_cast<VolControl *>(data), "UpdateInputBadge",
						  Qt::QueuedConnection);
		},
		this);
	sigs.emplace_back(
		obs_source_get_signal_handler(source), "input_side",
		[](void *data, calldata_t *) {
			QMetaObject::invokeMethod(static_cast<VolControl *>(data), "UpdateInputBadge",
						  Qt::QueuedConnection);
		},
		this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "filter_add", OBSFiltersChanged, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "filter_remove", OBSFiltersChanged, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "reorder_filters", OBSFiltersChanged, this);

	QWidget::connect(slider, &VolumeSlider::valueChanged, this, &VolControl::SliderChanged);
	QWidget::connect(mute, &MuteCheckBox::clicked, this, &VolControl::SetMuted);

	obs_fader_attach_source(obs_fader, source);
	obs_volmeter_attach_source(obs_volmeter, source);

	/* Call volume changed once to init the slider position and label */
	VolumeChanged();
	UpdateMonitorButton();
	RebuildBusSends();
	UpdateRouteKey();
	UpdateInputBadge();

	/* peak readout 4 times a second (text set only when it changes); the Windows recording
	 * level of an input every 3 s (it can be changed in Windows at any time) */
	UpdatePeakReadout(true);
	peakTimer = new QTimer(this);
	connect(peakTimer, &QTimer::timeout, this, [this] {
		UpdatePeakReadout();
		if (++levelCheckTick >= 12) {
			levelCheckTick = 0;
			CheckWindowsLevel();
		}
	});
	peakTimer->start(250);
	QTimer::singleShot(0, this, [this] { CheckWindowsLevel(); });
}

void VolControl::UpdatePeakReadout(bool)
{
	if (!peakKey || !volMeter)
		return;
	const float p = volMeter->maxPeak();
	QString t;
	if (!(p > -100.0f)) /* nothing yet (-inf), or not a number */
		t = QString(QChar('-')) + QChar(0x221e);
	else
		t = (p > 0.05f ? QStringLiteral("+") : QString()) + QString::number(p, 'f', 1);
	/* each skin's own signal colours (the theme's ok / warning / danger) */
	const int sk = Console::Modern() ? 1 : Console::Desk() ? 2 : 0;
	static const QColor quiet[] = {QColor(0x6f, 0x7a, 0x80), QColor(0x6e, 0x72, 0x7a), QColor(0x8d, 0x8c, 0x86)};
	static const QColor over[] = {QColor(0xff, 0x4a, 0x3d), QColor(0xff, 0x52, 0x52), QColor(0xff, 0x4a, 0x3d)};
	static const QColor hot[] = {QColor(0xf8, 0xac, 0x3d), QColor(0xf2, 0xc9, 0x4c), QColor(0xf2, 0xb8, 0x2a)};
	static const QColor fine[] = {QColor(0x9b, 0xd6, 0x8f), QColor(0x47, 0xd1, 0x6c), QColor(0x7b, 0xe0, 0x7b)};
	const QColor color = !(p > -100.0f) ? Console::Warm(quiet[sk]) : p >= 0.0f ? over[sk] : p >= -6.0f ? hot[sk] : fine[sk];
	QFont f = Console::MonoFont(10, 500);
	f.setPixelSize(peakFontPx);
	peakKey->set(t, color, f);
}

/* Windows inputs: is the device's recording level at unity (what a DAW gets through ASIO)? */
void VolControl::CheckWindowsLevel()
{
#ifdef _WIN32
	float off = 0.0f, dB = 0.0f;
	if (strcmp(obs_source_get_unversioned_id(source), "wasapi_input_capture") == 0) {
		OBSDataAutoRelease priv = obs_source_get_private_settings(source);
		if (!obs_data_get_bool(priv, "sp_ignore_win_level")) {
			OBSDataAutoRelease st = obs_source_get_settings(source);
			float unity = 0.0f, percent = 0.0f;
			if (GetCaptureDeviceLevel(obs_data_get_string(st, "device_id"), dB, unity, percent) &&
			    std::fabs(dB - unity) >= 0.5f)
				off = dB - unity;
		}
	}
	winLevelDb = dB;
	if (off != winLevelOffset) {
		winLevelOffset = off;
		UpdateInputBadge();
	}
#endif
}

void VolControl::InputBadgeLink(const QString &link)
{
	if (link == "side") {
		const int side = obs_source_get_input_side(source);
		if (!side)
			return;
		const auto mode = side == 1 ? OBS_INPUT_CHANNELS_MONO_LEFT : OBS_INPUT_CHANNELS_MONO_RIGHT;
		obs_source_set_input_channels(source, mode);
		blog(LOG_INFO, "[track] '%s' input channels: %d (sound on one side only)", obs_source_get_name(source),
		     (int)mode);
		if (OBSBasic *main = OBSBasic::Get())
			main->SaveProject();
		return;
	}
#ifdef _WIN32
	if (link == "lv") {
		/* the strip can be rebuilt (mixer relayout) while the question is open: the box
		 * belongs to the main window, and the strip is only touched again if it still exists */
		QPointer<VolControl> self(this);
		OBSSource src = source;
		const float levelDb = winLevelDb;
		QMessageBox box(OBSBasic::Get());
		box.setIcon(QMessageBox::Question);
		box.setWindowTitle(QTStr("Track.WinLevelTitle"));
		box.setText(QTStr("Track.WinLevelAsk")
				    .arg(QT_UTF8(obs_source_get_name(src)))
				    .arg(QString::number(levelDb, 'f', 1)));
		QPushButton *set = box.addButton(QTStr("Track.WinLevelSet"), QMessageBox::AcceptRole);
		QPushButton *ignore = box.addButton(QTStr("Track.WinLevelIgnore"), QMessageBox::ActionRole);
		box.addButton(QMessageBox::Cancel);
		box.setDefaultButton(set);
		box.exec();
		if (box.clickedButton() == set) {
			OBSDataAutoRelease st = obs_source_get_settings(src);
			float dB = 0.0f, unity = 0.0f, percent = 0.0f;
			const char *id = obs_data_get_string(st, "device_id");
			if (GetCaptureDeviceLevel(id, dB, unity, percent) && SetCaptureDeviceLevel(id, unity))
				blog(LOG_INFO, "[track] '%s': Windows recording level %.1f dB -> %.1f dB",
				     obs_source_get_name(src), dB, unity);
		} else if (box.clickedButton() == ignore) {
			OBSDataAutoRelease priv = obs_source_get_private_settings(src);
			obs_data_set_bool(priv, "sp_ignore_win_level", true);
			if (OBSBasic *main = OBSBasic::Get())
				main->SaveProject();
		}
		if (self)
			self->CheckWindowsLevel();
	}
#endif
}

void VolControl::UpdateMonitorButton()
{
	const obs_monitoring_type type = obs_source_get_monitoring_type(source);
	const bool on = type != OBS_MONITORING_TYPE_NONE;
	monitor->setChecked(on);
	const QPalette pal = palette();
	QColor off = pal.color(QPalette::WindowText);
	off.setAlpha(110);
	monitor->setIcon(headphone_icon(on ? pal.color(QPalette::Highlight) : off, !on));
	QString tip = type == OBS_MONITORING_TYPE_MONITOR_ONLY         ? QTStr("Basic.AdvAudio.Monitoring.MonitorOnly")
		      : type == OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT ? QTStr("Basic.AdvAudio.Monitoring.Both")
								       : QTStr("Basic.AdvAudio.Monitoring.None");
	monitor->setToolTip(QTStr("Basic.AdvAudio.Monitoring") + ": " + tip);
}

void VolControl::MonitorClicked(bool checked)
{
	const obs_monitoring_type prev = obs_source_get_monitoring_type(source);
	/* "monitor only" (heard in the headphones, kept off the stream): switching it off here would
	 * mean "output only" and put it on the stream. Change it in Advanced Audio Properties. */
	if (prev == OBS_MONITORING_TYPE_MONITOR_ONLY) {
		UpdateMonitorButton();
		return;
	}
	const obs_monitoring_type mt = checked ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT : OBS_MONITORING_TYPE_NONE;
	if (prev == mt)
		return;
	obs_source_set_monitoring_type(source, mt);
	UpdateMonitorButton();

	const char *name = obs_source_get_name(source);
	blog(LOG_INFO, "User changed audio monitoring for source '%s' to: %s", name ? name : "(null)",
	     checked ? "monitor and output" : "none");

	OBSBasic *main = OBSBasic::Get();
	if (!main)
		return;
	auto undo_redo = [](const std::string &uuid, obs_monitoring_type val) {
		OBSSourceAutoRelease s = obs_get_source_by_uuid(uuid.c_str());
		obs_source_set_monitoring_type(s, val);
	};
	const char *uuid = obs_source_get_uuid(source);
	main->undo_s.add_action(QTStr("Undo.MonitoringType.Change").arg(name),
				std::bind(undo_redo, std::placeholders::_1, prev),
				std::bind(undo_redo, std::placeholders::_1, mt), uuid, uuid);
	main->SaveProject();
}

void VolControl::changeEvent(QEvent *event)
{
	QFrame::changeEvent(event);
	if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange) {
		UpdateMonitorButton();
		RefreshBusSends();
	}
}

/* ---- bus send toggles: one button per "Bus Send" filter, shown only when there is one ---- */

static const char *BUS_SEND_ID = "audio_bus_send";

void VolControl::OBSFiltersChanged(void *data, calldata_t *)
{
	QMetaObject::invokeMethod(static_cast<VolControl *>(data), "RebuildBusSends", Qt::QueuedConnection);
}

void VolControl::OBSBusSendChanged(void *data, calldata_t *)
{
	QMetaObject::invokeMethod(static_cast<VolControl *>(data), "RefreshBusSends", Qt::QueuedConnection);
}

void VolControl::RebuildBusSends()
{
	if (fxBox)
		fxBox->Rebuild();
	UpdateRouteKey();
	emit TrackChanged();
	if (!busBox)
		return;

	std::vector<OBSSource> filters;
	obs_source_enum_filters(
		source,
		[](obs_source_t *, obs_source_t *filter, void *param) {
			const char *id = obs_source_get_unversioned_id(filter);
			if (id && strcmp(id, BUS_SEND_ID) == 0)
				static_cast<std::vector<OBSSource> *>(param)->emplace_back(filter);
		},
		&filters);

	/* nothing changed (same filters, same order): just refresh the buttons */
	bool same = filters.size() == busSends.size();
	for (size_t i = 0; same && i < filters.size(); i++)
		same = filters[i].Get() == busSends[i]->filter.Get();
	if (same) {
		busBox->setVisible(false); /* sends: ROUTE key (lit) and its window */
		RefreshBusSends();
		return;
	}

	busSends.clear(); /* disconnects the filter signals before the refs go */
	QBoxLayout *layout = static_cast<QBoxLayout *>(busBox->layout());
	while (QLayoutItem *item = layout->takeAt(0)) {
		delete item->widget();
		delete item;
	}

	for (OBSSource &filter : filters) {
		auto t = std::make_unique<BusSendToggle>();
		t->filter = filter;
		t->button = new QPushButton(busBox);
		t->button->setCheckable(true);
		t->button->setAutoDefault(false);
		t->button->setFocusPolicy(Qt::TabFocus);
		t->button->setSizePolicy(vertical ? QSizePolicy::Preferred : QSizePolicy::Maximum, QSizePolicy::Fixed);

		obs_source_t *f = filter;
		connect(t->button, &QPushButton::clicked, this, [this, f](bool checked) {
			obs_source_set_enabled(f, checked);
			const char *fname = obs_source_get_name(f);
			const char *sname = obs_source_get_name(source);
			blog(LOG_INFO, "User %s bus send filter '%s' on source '%s' from the audio mixer",
			     checked ? "enabled" : "disabled", fname ? fname : "(null)", sname ? sname : "(null)");
			RefreshBusSends();
			if (OBSBasic *main = OBSBasic::Get())
				main->SaveProject();
		});

		signal_handler_t *sh = obs_source_get_signal_handler(filter);
		t->sigs.emplace_back(sh, "enable", OBSBusSendChanged, this);
		t->sigs.emplace_back(sh, "rename", OBSBusSendChanged, this);
		t->sigs.emplace_back(sh, "update", OBSBusSendChanged, this);

		layout->addWidget(t->button);
		busSends.push_back(std::move(t));
	}
	if (!vertical)
		layout->addStretch(1);

	busBox->setVisible(false); /* sends: ROUTE key (lit) and its window */
	RefreshBusSends();
	if (vertical) /* the bus-send buttons add height: never squeeze the strip parts together */
		setMinimumHeight(QWidget::layout()->minimumSize().height());
}

/* vertical strip at the mixer zoom: every size, gap and font scaled alike (the look stays) */
void VolControl::ApplyZoom()
{
	if (!vertical || !zoneWidget)
		return;
	using Console::Zi;
	const double z = Console::Zoom();
	nameLabel->setFixedSize(Zi(60), Zi(24));
	/* the theme's style sheet sets label fonts: the size goes in the label's own sheet */
	volLabel->setFixedSize(Zi(56), Zi(20));
	volLabel->setFont(Console::MonoFont(11.5 * z, 500));
	volFontPx = std::max(1, Zi(11.5));
	volPadPx = Zi(4);
	volLabel->setProperty("look", 0); /* restyle with the new size */
	updateText();
	muteKey->setFixedSize(Zi(27), Zi(24));
	soloKey->setFixedSize(Zi(27), Zi(24));
	monitor->setFixedSize(Zi(29), Zi(24));
	routeKey->setFixedSize(Zi(29), Zi(24));
	keys2Layout->setSpacing(Zi(0));
	numberLabel->setFont(Console::LabelFont(11 * z, 700));
	numberLabel->setStyleSheet(QString("QLabel { color: %2; background: transparent; font-size: %1px; }")
					   .arg(std::max(7, Zi(11)))
					   .arg(Console::StripInk().name()));
	folderKey->setFixedSize(Zi(14), Zi(14));
	folderKey->setFont(Console::LabelFont(11 * z, 700));
	inputBadge->setFont(Console::LabelFont(9 * z, 700));
	peakKey->setFixedSize(Zi(56), Zi(15));
	peakFontPx = std::max(6, Zi(10));
	badgeFontPx = std::max(7, Zi(9));
	UpdatePeakReadout(true);
	UpdateInputBadge();
	fxBox->ApplyZoom();
	volMeter->setFixedWidth(Zi(12));
	slider->setFixedWidth(Zi(34));
	scaleWidget->setFixedWidth(Zi(20));
	const int kp = Console::TrackPad(Qt::Vertical, z);
	meterBoxLayout->setContentsMargins(0, kp, 0, kp);
	zoneLayout->setContentsMargins(0, Zi(4), 0, Zi(4));
	zoneLayout->setSpacing(std::max(1, Zi(2)));
	zoneWidget->setMinimumHeight(Zi(108 + 8)); /* design: fader zone at least 120 px (+ margins) */
	keysLayout->setSpacing(Zi(4));
	stripLayout->setContentsMargins(0, Zi(8), 0, Zi(8));
	stripLayout->setSpacing(Zi(5));
	setFixedWidth(Zi(Console::kStripWidth));
	/* never squeeze the parts on top of each other: below this the mixer area scrolls */
	stripLayout->invalidate();
	setMinimumHeight(stripLayout->minimumSize().height());
	update();
}

void VolControl::RefreshBusSends()
{
	UpdateRouteKey();

	/* "send only" / on-off / target may have changed bus membership: relayout (coalesced) -
	 * but only then: "update" also fires for every move of a send level in the ROUTE window */
	QString state;
	for (auto &t : busSends) {
		obs_source_t *f = t->filter;
		OBSDataAutoRelease st = obs_source_get_settings(f);
		state += QString("%1|%2|%3|%4|%5|%6|%7|%8;")
				 .arg(obs_source_enabled(f) ? 1 : 0)
				 .arg(obs_data_get_bool(st, "send_only") ? 1 : 0)
				 .arg(obs_data_get_int(st, "target_kind"))
				 .arg(QT_UTF8(obs_data_get_string(st, "target")))
				 .arg(QT_UTF8(obs_data_get_string(st, "target_name")))
				 .arg(QT_UTF8(obs_data_get_string(st, "bus")))
				 .arg(QT_UTF8(obs_data_get_string(st, "device_id")))
				 .arg(QT_UTF8(obs_data_get_string(st, "device_name")));
	}
	if (state != busSendsState) {
		busSendsState = state;
		emit TrackChanged();
	}
	/* the send buttons are not shown (the ROUTE key and window took their place) */
	if (!busBox || busSends.empty() || busBox->isHidden())
		return;

	const QPalette pal = palette();
	const QString on = pal.color(QPalette::Highlight).name();
	const QString onText = pal.color(QPalette::HighlightedText).name();
	QColor offText = pal.color(QPalette::WindowText);
	offText.setAlpha(140);

	for (auto &t : busSends) {
		obs_source_t *f = t->filter;
		const bool enabled = obs_source_enabled(f);
		const QString fname = QT_UTF8(obs_source_get_name(f));

		OBSDataAutoRelease st = obs_source_get_settings(f);
		/* where this "send to input device" filter sends: an input source, a Windows device, or
		 * (scenes from earlier versions) a bus name */
		QString bus;
		if (obs_data_get_int(st, "target_kind") == 2)
			bus = QT_UTF8(obs_data_get_string(st, "device_name")).trimmed();
		else
			bus = QT_UTF8(obs_data_get_string(st, "target_name")).trimmed();
		if (bus.isEmpty())
			bus = QT_UTF8(obs_data_get_string(st, "bus")).trimmed();
		if (bus.isEmpty())
			bus = QTStr("VolControl.BusSend.NoBus");

		QFontMetrics fm(t->button->font());
		const int maxw = vertical ? 90 : 140;
		const QString label = fm.elidedText(QString::fromUtf8("\u2192 ") + bus, Qt::ElideRight, maxw);
		t->button->setText(label);
		if (!vertical)
			t->button->setMinimumWidth(fm.horizontalAdvance(label) + 20);
		t->button->setChecked(enabled);
		t->button->setToolTip(
			QTStr("VolControl.BusSend.Tooltip")
				.arg(fname, bus,
				     enabled ? QTStr("VolControl.BusSend.On") : QTStr("VolControl.BusSend.Off")));
		t->button->setAccessibleName(QTStr("VolControl.BusSend.Accessible").arg(fname, bus));
		t->button->setStyleSheet(
			enabled ? QString("QPushButton { background: %1; color: %2; padding: 1px 6px; min-height: 18px; }")
					  .arg(on, onText)
				: QString("QPushButton { color: %1; padding: 1px 6px; min-height: 18px; text-decoration: line-through; }")
					  .arg(offText.name(QColor::HexArgb)));
	}
}

/* ---- drag & drop reordering of mixer strips ---- */

void VolControl::mousePressEvent(QMouseEvent *event)
{
	if (event->button() == Qt::LeftButton) {
		dragStart = event->position().toPoint();
		dragArmed = true;
	}
	QFrame::mousePressEvent(event);
}

void VolControl::mouseReleaseEvent(QMouseEvent *event)
{
	dragArmed = false;
	QFrame::mouseReleaseEvent(event);
}

void VolControl::mouseMoveEvent(QMouseEvent *event)
{
	if (!dragArmed || !(event->buttons() & Qt::LeftButton) ||
	    (event->position().toPoint() - dragStart).manhattanLength() < QApplication::startDragDistance()) {
		QFrame::mouseMoveEvent(event);
		return;
	}
	dragArmed = false;

	auto *mime = new QMimeData;
	mime->setData(VOL_MIME, QByteArray(obs_source_get_uuid(source)));
	/* owned by the main window: this strip may be deleted while the drag runs (source deactivated) */
	auto *drag = new QDrag(OBSBasic::Get());
	drag->setMimeData(mime);
	drag->setPixmap(grab().scaled(vertical ? QSize(60, 160) : QSize(240, 50), Qt::KeepAspectRatio,
				      Qt::SmoothTransformation));
	drag->exec(Qt::MoveAction); /* `this` may be gone now: touch nothing after this */
}

/* true if a drag carries another strip than this one */
static bool is_other_strip(const QMimeData *mime, obs_source_t *self)
{
	if (!mime->hasFormat(VOL_MIME))
		return false;
	return mime->data(VOL_MIME) != QByteArray(obs_source_get_uuid(self));
}

static int drop_side(const VolControl *w, const QPointF &pos)
{
	/* vertical strips sit side by side; horizontal ones are stacked */
	if (w->IsVertical())
		return pos.x() < w->width() / 2 ? -1 : 1;
	return pos.y() < w->height() / 2 ? -1 : 1;
}

void VolControl::dragEnterEvent(QDragEnterEvent *event)
{
	if (is_other_strip(event->mimeData(), source)) {
		dropSide = drop_side(this, event->position());
		event->acceptProposedAction();
		update();
	}
}

void VolControl::dragMoveEvent(QDragMoveEvent *event)
{
	if (!is_other_strip(event->mimeData(), source))
		return;
	const int side = drop_side(this, event->position());
	if (side != dropSide) {
		dropSide = side;
		update();
	}
	event->acceptProposedAction();
}

void VolControl::dragLeaveEvent(QDragLeaveEvent *)
{
	dropSide = 0;
	update();
}

void VolControl::dropEvent(QDropEvent *event)
{
	const int side = dropSide;
	dropSide = 0;
	update();
	if (!is_other_strip(event->mimeData(), source))
		return;
	const QByteArray uuid = event->mimeData()->data(VOL_MIME);
	OBSSourceAutoRelease moved = obs_get_source_by_uuid(uuid.constData());
	if (!moved)
		return;
	event->acceptProposedAction();
	emit MoveRequested(OBSSource(moved.Get()), this, side > 0);
}

void VolControl::ApplySkin()
{
	const bool modern = Console::Modern();
	if (vertical && stripLayout) {
		/* modern: the name band goes to the foot of the strip */
		const int at = stripLayout->indexOf(nameLabel);
		const int want = modern ? stripLayout->count() - 1 : 0;
		if (at >= 0 && at != want) {
			stripLayout->removeWidget(nameLabel);
			stripLayout->insertWidget(modern ? -1 : 0, nameLabel, 0, Qt::AlignHCenter);
		}
	}
	const bool desk = Console::Desk();
	nameLabel->SetBand(modern || desk ? Track::Color(source) : QColor());
	folderKey->setStyleSheet(QString("QPushButton { background: transparent; color: %1; border: none; padding: 0; "
					 "margin: 0; min-height: 0; }")
					 .arg(modern ? Console::AccentText().name() : desk ? QStringLiteral("#f0822e") : QStringLiteral("#f8ac3d")));
	UpdateInputBadge();
	if (vertical && zoneWidget)
		ApplyZoom(); /* number colour */
	else
		numberLabel->setStyleSheet(QString("QLabel { color: %1; background: transparent; }")
						   .arg(Console::StripInk().name()));
	updateText();
	update();
}

void VolControl::paintEvent(QPaintEvent *event)
{
	QPainter p(this);
	const bool modern = Console::Modern();
	/* the strip paints its own well (design: #232d33 -> #182026): the mixer scroll area is
	 * transparent, and without a background a moving fader cap left a smeared trail */
	QLinearGradient well(0, 0, vertical ? 0 : width(), vertical ? height() : 0);
	well.setColorAt(0, Console::StripTop());
	well.setColorAt(1, Console::StripBottom());
	p.fillRect(rect(), well);
	p.end();
	QFrame::paintEvent(event);
	p.begin(this);
	/* strip separators: dark line + faint highlight (modern: one dark line) */
	const QColor sepDark = modern ? Console::Warm(QColor(0x14, 0x15, 0x17)) : Console::Desk() ? QColor(0x1e, 0x1e, 0x1d) : QColor(0, 0, 0, 140);
	const QColor sepLight = modern ? Console::Warm(QColor(0x14, 0x15, 0x17)) : Console::Desk() ? QColor(0x64, 0x64, 0x61) : QColor(255, 255, 255, 13);
	if (vertical) {
		p.fillRect(width() - 2, 0, 1, height(), sepDark);
		p.fillRect(width() - 1, 0, 1, height(), sepLight);
	} else {
		p.fillRect(0, height() - 2, width(), 1, sepDark);
		p.fillRect(0, height() - 1, width(), 1, sepLight);
	}
	/* track colour: a bar on top of the strip / at the start of the row (modern: the name band
	 * carries it) */
	const QColor tc = Track::Color(source);
	if (modern || Console::Desk())
		nameLabel->SetBand(tc);
	if (tc.isValid() && !(modern && vertical)) {
		if (vertical)
			p.fillRect(QRect(0, 0, width() - 2, std::max(3, Console::Zi(5))), tc);
		else
			p.fillRect(QRect(0, 0, 4, height() - 2), tc);
	}
	/* folder (bus) marks: a bracket under the bus and its tracks (strips), a tree line (rows) */
	if (trackDepth > 0 || (trackChildren > 0 && !trackCollapsed)) {
		QColor fc = trackFolderColor.isValid() ? trackFolderColor
						       : (modern ? Console::AccentText()
							  : Console::Desk() ? QColor(0xf0, 0x82, 0x2e)
									    : QColor(0xf8, 0xac, 0x3d));
		if (vertical) {
			const int bh = std::max(2, Console::Zi(3));
			const int y = height() - bh - 1;
			const int x0 = trackChildren > 0 && trackDepth == 0 ? width() / 2 : 0;
			const int x1 = trackDepth > 0 && trackLast && trackChildren == 0 ? width() / 2 : width();
			p.fillRect(QRect(x0, y, x1 - x0, bh), fc);
			if (trackChildren > 0 && trackDepth == 0)
				p.fillRect(QRect(x0 - 1, y - Console::Zi(6), bh, Console::Zi(6) + bh), fc);
			if (trackDepth > 0 && trackLast && trackChildren == 0)
				p.fillRect(QRect(x1 - bh, y - Console::Zi(6), bh, Console::Zi(6) + bh), fc);
		} else {
			p.setPen(QPen(fc, 2));
			if (trackDepth > 0) {
				const int x = 10 + 16 * (trackDepth - 1) + 6;
				p.drawLine(x, 0, x, trackLast ? height() / 2 : height());
				p.drawLine(x, height() / 2, x + 8, height() / 2);
			}
			if (trackChildren > 0) {
				const int x = 10 + 16 * trackDepth + 6;
				p.drawLine(x, height() - 8, x, height());
			}
		}
	}
	if (!dropSide)
		return;
	p.setPen(Qt::NoPen);
	p.setBrush(palette().color(QPalette::Highlight));
	if (vertical)
		p.drawRect(dropSide < 0 ? 0 : width() - 3, 0, 3, height());
	else
		p.drawRect(0, dropSide < 0 ? 0 : height() - 3, width(), 3);
}

void VolControl::MuteKeyClicked(bool checked)
{
	mute->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
	SetMuted(checked);
	updateText();
}

void VolControl::SoloKeyClicked(bool checked)
{
	/* DAW-style solo: while any channel is soloed, only soloed channels reach the master
	 * (streaming, recording and monitoring). On air, ask once per session before the first solo. */
		static bool confirmedOnAir = false;
	/* the dialog runs an event loop: a scene switch may delete this strip meanwhile */
	QPointer<VolControl> self(this);
	OBSSource src = source;
	if (checked && !obs_monitor_solo_active() && !confirmedOnAir) {
		OBSBasic *main = OBSBasic::Get();
		const bool onAir = main && (main->StreamingActive() || main->RecordingActive());
		if (onAir) {
			QMessageBox::StandardButton b =
				QMessageBox::question(main, QTStr("Console.SoloOnAir.Title"),
						      QTStr("Console.SoloOnAir.Text"), QMessageBox::Yes | QMessageBox::No,
						      QMessageBox::No);
			if (b != QMessageBox::Yes) {
				if (self)
					soloKey->setChecked(false);
				return;
			}
			confirmedOnAir = true;
			if (!self)
				return;
		}
	}
	obs_source_set_monitor_solo(src, checked);
	emit ConsoleBus::Get() -> SoloChanged();
}

void VolControl::SetChannelNumber(int number)
{
	numberLabel->setText(QString::number(number));
	nameLabel->SetChannel(number - 1);
}

void VolControl::EnableSlider(bool enable)
{
	slider->setEnabled(enable);
}

VolControl::~VolControl()
{
	obs_fader_remove_callback(obs_fader, OBSVolumeChanged, this);
	obs_volmeter_remove_callback(obs_volmeter, OBSVolumeLevel, this);

	sigs.clear();
	busSends.clear();

	if (contextMenu)
		contextMenu->close();
}

void VolControl::refreshColors()
{
	volMeter->setBackgroundNominalColor(volMeter->getBackgroundNominalColor());
	volMeter->setBackgroundWarningColor(volMeter->getBackgroundWarningColor());
	volMeter->setBackgroundErrorColor(volMeter->getBackgroundErrorColor());
	volMeter->setForegroundNominalColor(volMeter->getForegroundNominalColor());
	volMeter->setForegroundWarningColor(volMeter->getForegroundWarningColor());
	volMeter->setForegroundErrorColor(volMeter->getForegroundErrorColor());
}

void VolControl::UpdateInputBadge()
{
	if (!inputBadge)
		return;
	const enum obs_input_channels mode = obs_source_get_input_channels(source);
	static const char *const text[] = {"", "M1", "M2", "M+"};
	static const char *const tip[] = {"", "Track.InputMonoLeft", "Track.InputMonoRight", "Track.InputMonoSum"};
	const int i = (int)mode >= 0 && (int)mode <= 3 ? (int)mode : 0;
	QStringList parts, tips;
	const QString amber = Console::Modern() ? Console::AccentText().name() : Console::Desk() ? QStringLiteral("#f0822e") : QStringLiteral("#f8ac3d");
	const QString warn = Console::Modern() ? "#ff5252" : "#ff6a3d";
	if (i) {
		parts << QString("<span style=\"color:%3; font-size:%2px;\">%1</span>")
				 .arg(text[i])
				 .arg(badgeFontPx)
				 .arg(amber);
		tips << QTStr("Track.InputBadgeTip").arg(QTStr(tip[i]));
	} else if (const int side = strcmp(obs_source_get_unversioned_id(source), "audio_bus_return") != 0
					    ? obs_source_get_input_side(source)
					    : 0) { /* a bus track carries what its tracks send: not an input */
		/* the sound comes in on one side only: offer what a DAW mono track does */
		parts << QString("<a href=\"side\" style=\"color:%3; text-decoration:none; font-size:%2px;\">%1</a>")
				 .arg(side == 1 ? "M1?" : "M2?")
				 .arg(badgeFontPx)
				 .arg(warn);
		tips << QTStr("Track.InputSideTip")
				.arg(QTStr(side == 1 ? "Track.SideLeft" : "Track.SideRight"))
				.arg(QTStr(side == 1 ? "Track.InputMonoLeft" : "Track.InputMonoRight"));
	}
	if (winLevelOffset != 0.0f) {
		parts << QString("<a href=\"lv\" style=\"color:%3; text-decoration:none; font-size:%2px;\">%1dB</a>")
				 .arg(QString::asprintf("%+.0f", winLevelOffset))
				 .arg(badgeFontPx)
				 .arg(warn);
		tips << QTStr("Track.WinLevelTip").arg(QString::number(winLevelDb, 'f', 1));
	}
	inputBadge->setText(parts.join(" "));
	inputBadge->setToolTip(tips.join("\n\n"));
	inputBadge->setVisible(!parts.isEmpty());
}

void VolControl::UpdateRouteKey()
{
	if (!routeKey)
		return;
	bool sends = false;
	for (OBSSource &f : Track::Sends(source))
		sends = sends || obs_source_enabled(f);
	routeKey->setChecked(sends);
}

void VolControl::RefreshTrackColor()
{
	update();
}

void VolControl::SetTrackInfo(int number, int depth, const QColor &folderColor, int children, bool collapsed,
			      bool lastInFolder)
{
	SetChannelNumber(number);
	trackDepth = depth;
	trackChildren = children;
	trackLast = lastInFolder;
	trackCollapsed = collapsed;
	trackFolderColor = folderColor;
	folderKey->setVisible(children > 0);
	folderKey->setText(collapsed ? QString::fromUtf8("\u25b8") : QString::fromUtf8("\u25be"));
	folderKey->setToolTip((collapsed ? QTStr("Track.Unfold") : QTStr("Track.Fold")).arg(children));
	if (!vertical && rowLayout) /* rows: tracks in a bus are indented under it */
		rowLayout->setContentsMargins(10 + 16 * depth, 2, 10, 2);
	update();
}
