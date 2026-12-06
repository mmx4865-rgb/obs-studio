/******************************************************************************
    StudioPulse: monitor (headphone) volume.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "MonitorVolume.hpp"
#include "ConsoleWidgets.hpp"
#include "TrackMixer.hpp"

#include <OBSApp.hpp>

#include <obs.h>
#include <util/config-file.h>

#include <QApplication>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QSlider>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

#include "moc_MonitorVolume.cpp"

namespace {
constexpr const char *kSection = "StudioPulse";
constexpr const char *kKey = "MonitorVolumeDb";
constexpr const char *kMasterKey = "MonitorMasterOnly";

double SavedDb()
{
	config_t *cfg = App()->GetUserConfig();
	if (!cfg || !config_has_user_value(cfg, kSection, kKey))
		return 0.0;
	const double db = config_get_double(cfg, kSection, kKey);
	if (!(db <= 0.0)) /* also NaN */
		return 0.0;
	return db < MonitorVolume::kMinDb ? -HUGE_VAL : db;
}

float DbToMul(double db)
{
	return std::isinf(db) ? 0.0f : (float)std::pow(10.0, db / 20.0);
}
} // namespace

void MonitorVolume::ApplySaved()
{
	obs_set_monitoring_volume(DbToMul(SavedDb()));
	config_t *cfg = App()->GetUserConfig();
	obs_set_monitor_master_only(cfg && config_get_bool(cfg, kSection, kMasterKey));
}

MonitorVolume::MonitorVolume(QWidget *parent) : QWidget(parent)
{
	auto *hl = new QHBoxLayout(this);
	hl->setContentsMargins(0, 0, 0, 0);
	hl->setSpacing(4);

	icon = new QLabel("PHONES");
	icon->setFont(Console::LabelFont(10, 700));
	icon->setStyleSheet("QLabel { color: #8c939b; background: transparent; }");
	icon->setCursor(Qt::PointingHandCursor);
	icon->installEventFilter(this);
	hl->addWidget(icon);

	slider = new QSlider(Qt::Horizontal);
	slider->setObjectName("monitorVolumeSlider");
	slider->setRange(kMinDb - 1, 0); /* kMinDb - 1 = off */
	slider->setSingleStep(1);
	slider->setPageStep(6);
	slider->setFixedWidth(70); /* the mixer toolbar is narrow: SOLO and the layout switch must still fit */
	slider->setFocusPolicy(Qt::NoFocus);
	slider->installEventFilter(this);
	hl->addWidget(slider);

	readout = new QLabel;
	readout->setFont(Console::LabelFont(11, 700));
	/* room for "-60 dB" in this font or in the theme's label font (a style sheet can replace
	 * it), so the minus sign is never cut off */
	const int need = std::max(QFontMetrics(readout->font()).horizontalAdvance("-60 dB"),
				  QFontMetrics(QApplication::font("QLabel")).horizontalAdvance("-60 dB"));
	readout->setMinimumWidth(need + 4);
	readout->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
	readout->installEventFilter(this);
	hl->addWidget(readout);

	const QString tip = QTStr("Console.MonitorVolumeTip");
	for (QWidget *w : {(QWidget *)icon, (QWidget *)slider, (QWidget *)readout})
		w->setToolTip(tip);

	auto toDb = [](int v) { return v < kMinDb ? -HUGE_VAL : (double)v; };
	/* applied live while dragging, saved once let go */
	connect(slider, &QSlider::valueChanged, this,
		[this, toDb](int v) { SetDb(toDb(v), !slider->isSliderDown()); });
	connect(slider, &QSlider::sliderReleased, this, [this, toDb] { SetDb(toDb(slider->value()), true); });

	const double db = SavedDb();
	{
		QSignalBlocker b(slider);
		slider->setValue(std::isinf(db) ? kMinDb - 1 : (int)std::lround(db));
	}
	SetDb(db, false);

	/* right-click PHONES: headphones = MASTER */
	icon->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(icon, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
		QMenu menu;
		QAction *a = menu.addAction(QTStr("Console.MonitorMaster"));
		a->setCheckable(true);
		a->setChecked(obs_get_monitor_master_only());
		if (menu.exec(icon->mapToGlobal(pos)) == a)
			SetMasterMode(a->isChecked());
	});
	/* routing changes (a new bus, a Master send switched): keep the buses that go straight out
	 * monitored while the mode is on */
	masterTimer = new QTimer(this);
	masterTimer->setInterval(2000);
	connect(masterTimer, &QTimer::timeout, this, [] { Track::ApplyMonitorMasterMode(true); });
	if (obs_get_monitor_master_only())
		masterTimer->start();
	ShowMasterMode();
}

void MonitorVolume::SetMasterMode(bool on)
{
	Track::ApplyMonitorMasterMode(on);
	if (on)
		masterTimer->start();
	else
		masterTimer->stop();
	if (config_t *cfg = App()->GetUserConfig()) {
		config_set_bool(cfg, kSection, kMasterKey, on);
		config_save_safe(cfg, "tmp", nullptr);
	}
	ShowMasterMode();
}

void MonitorVolume::ShowMasterMode()
{
	const bool on = obs_get_monitor_master_only();
	/* green while the headphones hear MASTER */
	icon->setStyleSheet(QString("QLabel { color: %1; background: transparent; }").arg(on ? "#6fbf73" : "#8c939b"));
	const QString tip = QTStr("Console.MonitorVolumeTip") + "\n\n" +
			    QTStr(on ? "Console.MonitorMasterOn" : "Console.MonitorMasterOff");
	for (QWidget *w : {(QWidget *)icon, (QWidget *)slider, (QWidget *)readout})
		w->setToolTip(tip);
}

void MonitorVolume::Show(double db)
{
	const bool off = std::isinf(db);
	readout->setText(off ? QTStr("Console.MonitorVolumeOff")
			     : (db > -0.5 ? QStringLiteral("0 dB") : QString("%1 dB").arg((int)std::lround(db))));
	/* lit amber while the headphones are turned down, so nobody wonders where the sound went */
	const char *color = off ? "#e0533d" : (db > -0.5 ? "#8c939b" : "#f8ac3d");
	readout->setStyleSheet(QString("QLabel { color: %1; background: transparent; }").arg(color));
}

void MonitorVolume::SetDb(double db, bool save)
{
	obs_set_monitoring_volume(DbToMul(db));
	Show(db);
	if (!save)
		return;
	config_t *cfg = App()->GetUserConfig();
	if (!cfg)
		return;
	config_set_double(cfg, kSection, kKey, std::isinf(db) ? -100.0 : db);
	config_save_safe(cfg, "tmp", nullptr);
}

bool MonitorVolume::eventFilter(QObject *obj, QEvent *event)
{
	/* double-click (slider or readout): back to 0 dB; click on the headphones: off / back */
	if (event->type() == QEvent::MouseButtonDblClick && (obj == slider || obj == readout)) {
		slider->setValue(0);
		return true;
	}
	if (event->type() == QEvent::MouseButtonPress && obj == icon &&
	    static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton) {
		if (slider->value() >= kMinDb) {
			lastOn = slider->value();
			slider->setValue(kMinDb - 1);
		} else {
			slider->setValue(lastOn);
		}
		return true;
	}
	if (event->type() == QEvent::Wheel && (obj == readout || obj == slider)) {
		const int d = static_cast<QWheelEvent *>(event)->angleDelta().y();
		slider->setValue(slider->value() + (d > 0 ? 1 : d < 0 ? -1 : 0));
		return true;
	}
	return QWidget::eventFilter(obj, event);
}
