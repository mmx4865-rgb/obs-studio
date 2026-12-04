/******************************************************************************
    StudioPulse (DAW): multitrack recording controls.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "MultitrackRec.hpp"
#include "ConsoleWidgets.hpp"
#include "OBSBasic.hpp"
#include "OBSBasicStatusBar.hpp"
#include "TrackMixer.hpp"
#include "VolControl.hpp"

#include <utility/MultitrackRecorder.hpp>
#include <qt-wrappers.hpp>

#include <QApplication>
#include <QCheckBox>
#include <QFileInfo>
#include <QMainWindow>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QStatusBar>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cstring>

#include "moc_MultitrackRec.cpp"

#define CFG "StudioPulse"

static MultitrackRecUI *g_ui = nullptr;

/* ------------------------------------------------------------------------------------------ */

namespace MTRecArm {

bool Armed(obs_source_t *source)
{
	if (!source)
		return false;
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	if (obs_data_has_user_value(priv, "track_rec_arm"))
		return obs_data_get_bool(priv, "track_rec_arm");
	const char *id = obs_source_get_unversioned_id(source);
	return !(id && strcmp(id, "audio_bus_return") == 0);
}

void SetArmed(obs_source_t *source, bool armed)
{
	if (!source)
		return;
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	obs_data_set_bool(priv, "track_rec_arm", armed);
	emit ConsoleBus::Get() -> ArmChanged();
}

} // namespace MTRecArm

static MTRec::Format FormatFromConfig()
{
	const char *f = config_get_string(App()->GetUserConfig(), CFG, "MTRecFormat");
	if (f && strcmp(f, "wavf") == 0)
		return MTRec::Format::WavFloat;
	if (f && strcmp(f, "flac24") == 0)
		return MTRec::Format::Flac24;
	if (f && strcmp(f, "flac16") == 0)
		return MTRec::Format::Flac16;
	return MTRec::Format::Wav24;
}

static const char *FormatKey(int index)
{
	static const char *keys[] = {"wav24", "wavf", "flac24", "flac16"};
	return keys[std::clamp(index, 0, 3)];
}

static bool MasterFromConfig()
{
	config_t *c = App()->GetUserConfig();
	return config_has_user_value(c, CFG, "MTRecMaster") ? config_get_bool(c, CFG, "MTRecMaster") : true;
}

static QString BaseDir()
{
	const char *p = config_get_string(App()->GetUserConfig(), CFG, "MTRecPath");
	if (p && *p)
		return QT_UTF8(p);
	OBSBasic *main = OBSBasic::Get();
	const char *rec = main ? main->GetCurrentOutputPath() : nullptr;
	return (rec && *rec) ? QT_UTF8(rec) : QDir::homePath();
}

/* ------------------------------------------------------------------------------------------ */

TrackArmKey::TrackArmKey(obs_source_t *source, QWidget *parent) : QPushButton(parent), weak(OBSGetWeakRef(source))
{
	setCheckable(true);
	setAutoDefault(false);
	setFocusPolicy(Qt::TabFocus);
	setCursor(Qt::PointingHandCursor);
	setFixedSize(14, 14);
	connect(this, &QPushButton::clicked, this, [this](bool on) {
		OBSSource s = OBSGetStrongRef(weak);
		if (s && !MTRec::Recorder::Get().Busy())
			MTRecArm::SetArmed(s, on);
		Refresh();
	});
	connect(ConsoleBus::Get(), &ConsoleBus::ArmChanged, this, &TrackArmKey::Refresh);
	connect(ConsoleBus::Get(), &ConsoleBus::MultitrackChanged, this, &TrackArmKey::Refresh);
	Refresh();
}

void TrackArmKey::Refresh()
{
	OBSSource s = OBSGetStrongRef(weak);
	const bool armed = s && MTRecArm::Armed(s);
	const bool busy = MTRec::Recorder::Get().Busy();
	setChecked(armed);
	setEnabled(!busy);
	const QString name = s ? QT_UTF8(obs_source_get_name(s)) : QString();
	setToolTip((armed ? QTStr("MTRec.ArmOnTip") : QTStr("MTRec.ArmOffTip")).arg(name));
	setAccessibleName(QTStr("MTRec.ArmName").arg(name));
	update();
}

void TrackArmKey::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	const qreal d = std::min(width(), height()) - 3.0;
	QRectF r((width() - d) / 2.0, (height() - d) / 2.0, d, d);
	const bool armed = isChecked();
	const bool rec = MTRec::Recorder::Get().Recording();
	if (armed) {
		QRadialGradient g(r.center().x(), r.top() + d * 0.35, d * 0.7);
		g.setColorAt(0, rec ? QColor(0xff, 0x8a, 0x70) : QColor(0xe0, 0x5a, 0x48));
		g.setColorAt(1, rec ? QColor(0xd0, 0x20, 0x10) : QColor(0x8a, 0x22, 0x18));
		p.setBrush(g);
		p.setPen(QPen(QColor(0, 0, 0, 170), 1));
	} else {
		p.setBrush(QColor(0x2a, 0x2d, 0x31));
		p.setPen(QPen(QColor(0x6a, 0x40, 0x3a), 1.2));
	}
	p.drawEllipse(r);
	if (hasFocus()) {
		p.setBrush(Qt::NoBrush);
		p.setPen(QPen(QColor(0x9c, 0xd2, 0xff), 1));
		p.drawEllipse(r.adjusted(-1, -1, 1, 1));
	}
}

/* ------------------------------------------------------------------------------------------ */

MultitrackRecUI::MultitrackRecUI(QWidget *mainWindow) : QObject(mainWindow), main(mainWindow)
{
	g_ui = this;
	poll.setInterval(200);
	connect(&poll, &QTimer::timeout, this, &MultitrackRecUI::Poll);
	poll.start();
}

MultitrackRecUI::~MultitrackRecUI()
{
	if (g_ui == this)
		g_ui = nullptr;
}

MultitrackRecUI *MultitrackRecUI::Get()
{
	return g_ui;
}

void MultitrackRecUI::ShowStatus(const QString &text, int ms)
{
	OBSBasic *basic = OBSBasic::Get();
	if (auto *sb = basic ? qobject_cast<OBSBasicStatusBar *>(basic->statusBar()) : nullptr)
		sb->showMessage(text, ms);
}

QWidget *MultitrackRecUI::ToolbarWidget()
{
	if (bar)
		return bar;
	auto *w = new QWidget;
	w->setObjectName("multitrackRecBar");
	auto *l = new QHBoxLayout(w);
	l->setContentsMargins(0, 0, 6, 0);
	l->setSpacing(4);

	recKey = new LampKey(LampKey::Mute, Console::Engrave("MTRec.Key"), w);
	recKey->setCheckable(true);
	recKey->setFixedSize(58, 20);
	recKey->setToolTip(QTStr("MTRec.KeyTip"));
	recKey->setAccessibleName(QTStr("MTRec.KeyTip"));
	recKey->setContextMenuPolicy(Qt::CustomContextMenu);
	connect(recKey, &QPushButton::clicked, this, [this] {
		Toggle();
		RefreshKeys(); /* the lamp follows the recorder, not the click */
	});
	connect(recKey, &QWidget::customContextMenuRequested, this, &MultitrackRecUI::KeyMenu);

	timeLabel = new QLabel("0:00:00");
	timeLabel->setFont(Console::MonoFont(11.5, 500));
	timeLabel->setMinimumWidth(52);
	timeLabel->setAlignment(Qt::AlignCenter);
	timeLabel->setToolTip(QTStr("MTRec.TimeTip"));

	markKey = new LampKey(LampKey::Route, Console::Engrave("MTRec.Mark"), w);
	markKey->setFixedSize(46, 20);
	markKey->setToolTip(QTStr("MTRec.MarkTip"));
	markKey->setAccessibleName(QTStr("MTRec.MarkTip"));
	connect(markKey, &QPushButton::clicked, this, [this] {
		if (QApplication::keyboardModifiers() & Qt::ShiftModifier)
			AddNamedMarker();
		else
			AddMarker();
	});

	auto *setKey = new QPushButton(QString::fromUtf8("⋯"), w);
	setKey->setAutoDefault(false);
	setKey->setFixedSize(22, 20);
	setKey->setToolTip(QTStr("MTRec.SettingsTip"));
	setKey->setAccessibleName(QTStr("MTRec.SettingsTip"));
	setKey->setStyleSheet("QPushButton { background: qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 #3d4146, "
			      "stop:1 #27292d); color: #9aa0a6; border: 1px solid #000; border-radius: 2px; "
			      "padding: 0; margin: 0; min-height: 0; max-height: 20px; }");
	connect(setKey, &QPushButton::clicked, this, &MultitrackRecUI::OpenSettings);

	l->addWidget(recKey);
	l->addWidget(timeLabel);
	l->addWidget(markKey);
	l->addWidget(setKey);
	bar = w;
	RefreshKeys();
	return w;
}

void MultitrackRecUI::RefreshKeys()
{
	auto &rec = MTRec::Recorder::Get();
	const bool recording = rec.Recording();
	const bool busy = rec.Busy();
	if (recKey) {
		recKey->setChecked(recording);
		recKey->setEnabled(recording || !busy); /* finishing: wait */
	}
	if (markKey)
		markKey->setEnabled(recording);
	if (timeLabel) {
		const double s = rec.Seconds();
		const long long t = (long long)s;
		QString text = QString("%1:%2:%3")
				       .arg(t / 3600)
				       .arg(t / 60 % 60, 2, 10, QChar('0'))
				       .arg(t % 60, 2, 10, QChar('0'));
		if (busy && !recording)
			text = QTStr("MTRec.Finishing");
		timeLabel->setText(text);
		timeLabel->setStyleSheet(recording ? "QLabel { color: #ff6a52; background: transparent; }"
						   : "QLabel { color: #8a949a; background: transparent; }");
	}
}

void MultitrackRecUI::Poll()
{
	RefreshKeys();
	std::string dir, error;
	if (!MTRec::Recorder::Get().TakeFinished(dir, error))
		return;
	lastDir = dir;
	emit ConsoleBus::Get() -> MultitrackChanged();
	ShowStatus(QTStr("MTRec.Saved").arg(QT_UTF8(dir.c_str())), 15000);
	if (!error.empty())
		OBSMessageBox::warning(main, QTStr("MTRec.Title"),
				       QTStr("MTRec.FinishError").arg(QT_UTF8(error.c_str()), QT_UTF8(dir.c_str())));
}

void MultitrackRecUI::Toggle()
{
	if (MTRec::Recorder::Get().Recording())
		StopRecording();
	else
		StartRecording();
}

void MultitrackRecUI::StartRecording()
{
	auto &rec = MTRec::Recorder::Get();
	if (rec.Busy())
		return;
	OBSBasic *basic = OBSBasic::Get();
	if (!basic)
		return;

	MTRec::SessionSpec spec;
	for (VolControl *v : basic->MixerTracksInOrder()) {
		obs_source_t *s = v->GetSource();
		if (!s || !MTRecArm::Armed(s))
			continue;
		MTRec::TrackSpec t;
		t.source = s;
		t.name = obs_source_get_name(s) ? obs_source_get_name(s) : "";
		t.number = v->TrackNumber();
		const QColor c = Track::Color(s);
		if (c.isValid())
			t.color = (uint32_t)(c.rgb() & 0xFFFFFF);
		spec.tracks.push_back(std::move(t));
	}
	spec.master = MasterFromConfig();
	spec.format = FormatFromConfig();
	if (spec.tracks.empty() && !spec.master) {
		OBSMessageBox::warning(main, QTStr("MTRec.Title"), QTStr("MTRec.NothingArmed"));
		return;
	}

	const QString title =
		QString("StudioPulse %1").arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss"));
	QString dir = QDir(BaseDir()).filePath(title);
	for (int i = 2; QDir(dir).exists(); i++)
		dir = QDir(BaseDir()).filePath(QString("%1 (%2)").arg(title).arg(i));
	if (!QDir().mkpath(dir)) {
		OBSMessageBox::warning(main, QTStr("MTRec.Title"), QTStr("MTRec.FolderError").arg(dir));
		return;
	}
	spec.dir = QT_TO_UTF8(QDir::toNativeSeparators(dir));
	spec.title = QT_TO_UTF8(QFileInfo(dir).fileName());

	std::string error;
	if (!rec.Start(spec, error)) {
		OBSMessageBox::warning(main, QTStr("MTRec.Title"),
				       QTStr("MTRec.StartError").arg(QT_UTF8(error.c_str())));
		return;
	}
	emit ConsoleBus::Get() -> MultitrackChanged();
	RefreshKeys();
}

void MultitrackRecUI::StopRecording()
{
	MTRec::Recorder::Get().Stop();
	emit ConsoleBus::Get() -> MultitrackChanged();
	RefreshKeys();
}

void MultitrackRecUI::AddMarker()
{
	const int n = MTRec::Recorder::Get().AddMarker();
	if (n)
		ShowStatus(QTStr("MTRec.MarkerAdded").arg(n), 3000);
}

void MultitrackRecUI::AddNamedMarker()
{
	auto &rec = MTRec::Recorder::Get();
	if (!rec.Recording())
		return;
	/* the marker is placed when asked, not when the name is typed */
	const int n = rec.AddMarker();
	if (!n)
		return;
	bool ok = false;
	const QString name = QInputDialog::getText(main, QTStr("MTRec.Title"), QTStr("MTRec.MarkerName"),
						   QLineEdit::Normal, QString("M%1").arg(n), &ok);
	if (ok && !name.trimmed().isEmpty())
		MTRec::Recorder::Get().RenameMarker(n, QT_TO_UTF8(name.trimmed()));
}

void MultitrackRecUI::KeyMenu()
{
	QMenu menu;
	QAction *settings = menu.addAction(QTStr("MTRec.Settings"));
	QAction *open = menu.addAction(QTStr("MTRec.OpenFolder"));
	open->setEnabled(!lastDir.empty());
	QAction *named = menu.addAction(QTStr("MTRec.AddNamedMarker"));
	named->setEnabled(MTRec::Recorder::Get().Recording());
	QPointer<MultitrackRecUI> guard(this);
	QAction *a = menu.exec(QCursor::pos());
	if (!guard || !a)
		return;
	if (a == settings)
		OpenSettings();
	else if (a == open)
		QDesktopServices::openUrl(QUrl::fromLocalFile(QT_UTF8(lastDir.c_str())));
	else if (a == named)
		AddNamedMarker();
}

void MultitrackRecUI::OpenSettings()
{
	MultitrackRecSettings dlg(main);
	dlg.exec();
}

/* ------------------------------------------------------------------------------------------ */

MultitrackRecSettings::MultitrackRecSettings(QWidget *parent) : QDialog(parent)
{
	setWindowTitle(QTStr("MTRec.SettingsTitle"));
	setWindowFlags(windowFlags() & ~Qt::WindowContextHelpButtonHint);
	const bool busy = MTRec::Recorder::Get().Busy();

	auto *v = new QVBoxLayout(this);
	auto *form = new QFormLayout;
	format = new QComboBox;
	format->addItem(QTStr("MTRec.Format.Wav24"));
	format->addItem(QTStr("MTRec.Format.WavFloat"));
	format->addItem(QTStr("MTRec.Format.Flac24"));
	format->addItem(QTStr("MTRec.Format.Flac16"));
	format->setCurrentIndex((int)FormatFromConfig());
	form->addRow(QTStr("MTRec.Format"), format);

	auto *pathRow = new QHBoxLayout;
	path = new QLineEdit(QT_UTF8(config_get_string(App()->GetUserConfig(), CFG, "MTRecPath")));
	OBSBasic *basic = OBSBasic::Get();
	const char *recPath = basic ? basic->GetCurrentOutputPath() : nullptr;
	path->setPlaceholderText(QTStr("MTRec.PathDefault").arg(QT_UTF8(recPath ? recPath : "")));
	auto *browse = new QPushButton(QTStr("Browse"));
	browse->setAutoDefault(false);
	connect(browse, &QPushButton::clicked, this, [this] {
		const QString d = QFileDialog::getExistingDirectory(this, QTStr("MTRec.Path"),
								    path->text().isEmpty() ? BaseDir() : path->text());
		if (!d.isEmpty())
			path->setText(QDir::toNativeSeparators(d));
	});
	pathRow->addWidget(path, 1);
	pathRow->addWidget(browse);
	form->addRow(QTStr("MTRec.Path"), pathRow);

	master = new QCheckBox(QTStr("MTRec.Master"));
	master->setChecked(MasterFromConfig());
	form->addRow(QString(), master);
	v->addLayout(form);

	auto *tl = new QLabel(QTStr("MTRec.Tracks"));
	v->addWidget(tl);
	tracks = new QListWidget;
	tracks->setMinimumHeight(160);
	if (basic) {
		for (VolControl *vc : basic->MixerTracksInOrder()) {
			obs_source_t *s = vc->GetSource();
			auto *item = new QListWidgetItem(QString("%1  %2")
								 .arg(vc->TrackNumber(), 2, 10, QChar('0'))
								 .arg(QT_UTF8(obs_source_get_name(s))));
			item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
			item->setCheckState(MTRecArm::Armed(s) ? Qt::Checked : Qt::Unchecked);
			tracks->addItem(item);
			trackSources.push_back(OBSGetWeakRef(s));
		}
	}
	v->addWidget(tracks, 1);

	auto *note = new QLabel(QTStr("MTRec.Note"));
	note->setWordWrap(true);
	note->setStyleSheet("QLabel { color: #8a949a; }");
	v->addWidget(note);
	if (busy) {
		auto *b = new QLabel(QTStr("MTRec.BusyNote"));
		b->setWordWrap(true);
		v->addWidget(b);
	}

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	connect(buttons, &QDialogButtonBox::accepted, this, [this] {
		Save();
		accept();
	});
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	v->addWidget(buttons);

	for (QWidget *w : std::initializer_list<QWidget *>{format, path, browse, master, tracks})
		w->setEnabled(!busy);
	resize(480, 520);
}

void MultitrackRecSettings::Save()
{
	if (MTRec::Recorder::Get().Busy())
		return;
	config_t *c = App()->GetUserConfig();
	config_set_string(c, CFG, "MTRecFormat", FormatKey(format->currentIndex()));
	config_set_string(c, CFG, "MTRecPath", QT_TO_UTF8(path->text().trimmed()));
	config_set_bool(c, CFG, "MTRecMaster", master->isChecked());
	config_save_safe(c, "tmp", nullptr);
	for (int i = 0; i < tracks->count() && i < (int)trackSources.size(); i++) {
		OBSSource s = OBSGetStrongRef(trackSources[i]);
		const bool on = tracks->item(i)->checkState() == Qt::Checked;
		if (s && MTRecArm::Armed(s) != on)
			MTRecArm::SetArmed(s, on);
	}
}
