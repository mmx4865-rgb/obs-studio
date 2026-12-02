#include "VolControl.hpp"
#include "VolumeMeter.hpp"
#include "OBSBasic.hpp"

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
#include <QSvgRenderer>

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
	slider->setValue((int)(obs_fader_get_deflection(obs_fader) * FADER_PRECISION));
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

	obs_fader_set_deflection(obs_fader, float(vol) / FADER_PRECISION);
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
	QString text;
	float db = obs_fader_get_db(obs_fader);

	if (db < -96.0f)
		text = "-inf dB";
	else
		text = QString::number(db, 'f', 1).append(" dB");

	volLabel->setText(text);

	bool muted = obs_source_muted(source);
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
	nameLabel = new OBSSourceLabel(source);
	volLabel = new QLabel();
	mute = new MuteCheckBox();

	volLabel->setObjectName("volLabel");
	volLabel->setAlignment(Qt::AlignCenter);

#ifdef __APPLE__
	mute->setAttribute(Qt::WA_LayoutUsesWidgetRect);
#endif

	QString sourceName = obs_source_get_name(source);
	setObjectName(sourceName);

	if (showConfig) {
		config = new QPushButton(this);
		config->setProperty("class", "icon-dots-vert");
		config->setAutoDefault(false);

		config->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);

		config->setAccessibleName(QTStr("VolControl.Properties").arg(sourceName));

		connect(config, &QAbstractButton::clicked, this, &VolControl::EmitConfigClicked);
	}

	/* Headphone button next to mute: monitoring on (monitor and output) / off. */
	monitor = new QPushButton(this);
	monitor->setCheckable(true);
	monitor->setAutoDefault(false);
	monitor->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	monitor->setAccessibleName(QTStr("VolControl.Monitor").arg(sourceName));
	connect(monitor, &QPushButton::clicked, this, &VolControl::MonitorClicked);
	monitor->setVisible(obs_audio_monitoring_available());

	setAcceptDrops(true);

	QVBoxLayout *mainLayout = new QVBoxLayout;
	mainLayout->setContentsMargins(0, 0, 0, 0);
	mainLayout->setSpacing(0);

	if (vertical) {
		QHBoxLayout *nameLayout = new QHBoxLayout;
		QHBoxLayout *controlLayout = new QHBoxLayout;
		QHBoxLayout *volLayout = new QHBoxLayout;
		QFrame *meterFrame = new QFrame;
		QHBoxLayout *meterLayout = new QHBoxLayout;

		volMeter = new VolumeMeter(nullptr, obs_volmeter, true);
		slider = new VolumeSlider(obs_fader, Qt::Vertical);
		slider->setLayoutDirection(Qt::LeftToRight);
		slider->setDisplayTicks(true);

		nameLayout->setAlignment(Qt::AlignCenter);
		meterLayout->setAlignment(Qt::AlignCenter);
		controlLayout->setAlignment(Qt::AlignCenter);
		volLayout->setAlignment(Qt::AlignCenter);

		meterFrame->setObjectName("volMeterFrame");

		nameLayout->setContentsMargins(0, 0, 0, 0);
		nameLayout->setSpacing(0);
		nameLayout->addWidget(nameLabel);

		controlLayout->setContentsMargins(0, 0, 0, 0);
		controlLayout->setSpacing(0);

		controlLayout->addWidget(monitor);
		controlLayout->addWidget(mute);

		if (showConfig) {
			controlLayout->addWidget(config);
		}

		meterLayout->setContentsMargins(0, 0, 0, 0);
		meterLayout->setSpacing(0);
		meterLayout->addWidget(slider);
		meterLayout->addWidget(volMeter);

		meterFrame->setLayout(meterLayout);

		volLayout->setContentsMargins(0, 0, 0, 0);
		volLayout->setSpacing(0);
		volLayout->addWidget(volLabel);
		volLayout->addItem(new QSpacerItem(0, 0, QSizePolicy::MinimumExpanding, QSizePolicy::Minimum));

		mainLayout->addItem(nameLayout);
		mainLayout->addItem(volLayout);
		mainLayout->addWidget(meterFrame);
		mainLayout->addItem(controlLayout);
		busBox = new QWidget(this);
		auto *busLayout = new QVBoxLayout(busBox);
		busLayout->setContentsMargins(2, 2, 2, 0);
		busLayout->setSpacing(2);
		mainLayout->addWidget(busBox);

		volMeter->setFocusProxy(slider);

		// Default size can cause clipping of long names in vertical layout.
		QFont font = nameLabel->font();
		QFontInfo info(font);
		nameLabel->setFont(font);

		setMaximumWidth(110);
	} else {
		QHBoxLayout *textLayout = new QHBoxLayout;
		QHBoxLayout *controlLayout = new QHBoxLayout;
		QFrame *meterFrame = new QFrame;
		QVBoxLayout *meterLayout = new QVBoxLayout;
		QVBoxLayout *buttonLayout = new QVBoxLayout;

		volMeter = new VolumeMeter(nullptr, obs_volmeter, false);
		volMeter->setSizePolicy(QSizePolicy::MinimumExpanding, QSizePolicy::Preferred);

		slider = new VolumeSlider(obs_fader, Qt::Horizontal);
		slider->setLayoutDirection(Qt::LeftToRight);
		slider->setDisplayTicks(true);

		textLayout->setContentsMargins(0, 0, 0, 0);
		textLayout->addWidget(nameLabel);
		textLayout->addWidget(volLabel);
		textLayout->setAlignment(nameLabel, Qt::AlignLeft);
		textLayout->setAlignment(volLabel, Qt::AlignRight);

		meterFrame->setObjectName("volMeterFrame");
		meterFrame->setLayout(meterLayout);

		meterLayout->setContentsMargins(0, 0, 0, 0);
		meterLayout->setSpacing(0);

		meterLayout->addWidget(volMeter);
		meterLayout->addWidget(slider);

		buttonLayout->setContentsMargins(0, 0, 0, 0);
		buttonLayout->setSpacing(0);

		if (showConfig) {
			buttonLayout->addWidget(config);
		}
		buttonLayout->addItem(new QSpacerItem(0, 0, QSizePolicy::Minimum, QSizePolicy::MinimumExpanding));
		buttonLayout->addWidget(monitor);
		buttonLayout->addWidget(mute);

		controlLayout->addItem(buttonLayout);
		controlLayout->addWidget(meterFrame);

		mainLayout->addItem(textLayout);
		mainLayout->addItem(controlLayout);
		busBox = new QWidget(this);
		auto *busLayout = new QHBoxLayout(busBox);
		busLayout->setContentsMargins(0, 2, 0, 0);
		busLayout->setSpacing(4);
		busLayout->addStretch(1);
		mainLayout->addWidget(busBox);

		volMeter->setFocusProxy(slider);
	}

	setLayout(mainLayout);

	nameLabel->setText(sourceName);

	slider->setMinimum(0);
	slider->setMaximum(int(FADER_PRECISION));

	bool muted = obs_source_muted(source);
	bool unassigned = IsSourceUnassigned(source);
	mute->setCheckState(GetCheckState(muted, unassigned));
	volMeter->muted = muted || unassigned;
	mute->setAccessibleName(QTStr("VolControl.Mute").arg(sourceName));
	obs_fader_add_callback(obs_fader, OBSVolumeChanged, this);
	obs_volmeter_add_callback(obs_volmeter, OBSVolumeLevel, this);

	sigs.emplace_back(obs_source_get_signal_handler(source), "mute", OBSVolumeMuted, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "audio_mixers", OBSMixersOrMonitoringChanged, this);
	sigs.emplace_back(obs_source_get_signal_handler(source), "audio_monitoring", OBSMixersOrMonitoringChanged,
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
		busBox->setVisible(!busSends.empty());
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

	busBox->setVisible(!busSends.empty());
	RefreshBusSends();
}

void VolControl::RefreshBusSends()
{
	if (!busBox || busSends.empty())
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
		const long long kind = obs_data_has_user_value(st, "target_kind") ? obs_data_get_int(st, "target_kind") : 0;
		if (kind == 1)
			bus = QT_UTF8(obs_data_get_string(st, "target_name")).trimmed();
		else if (kind == 2)
			bus = QT_UTF8(obs_data_get_string(st, "device_name")).trimmed();
		else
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

void VolControl::paintEvent(QPaintEvent *event)
{
	QFrame::paintEvent(event);
	if (!dropSide)
		return;
	QPainter p(this);
	p.setPen(Qt::NoPen);
	p.setBrush(palette().color(QPalette::Highlight));
	if (vertical)
		p.drawRect(dropSide < 0 ? 0 : width() - 3, 0, 3, height());
	else
		p.drawRect(0, dropSide < 0 ? 0 : height() - 3, width(), 3);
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
