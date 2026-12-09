/******************************************************************************
    StudioPulse: loudness dock.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "LoudnessDock.hpp"

#include <OBSApp.hpp>
#include <widgets/ConsoleWidgets.hpp>

#include <util/config-file.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QHBoxLayout>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

#include "moc_LoudnessDock.cpp"

namespace {
constexpr const char *kSection = "StudioPulse";
constexpr double kTargets[] = {-14.0, -16.0, -18.0, -23.0, -24.0};

/* BS.1770 weight per channel in libobs' channel order */
std::vector<double> Weights(enum speaker_layout layout, size_t channels)
{
	std::vector<double> w(channels, 1.0);
	switch (layout) {
	case SPEAKERS_2POINT1: /* FL FR LFE */
		if (channels > 2)
			w[2] = 0.0;
		break;
	/* 1.41 only for channels at 60-120 degrees (BS.1770-4 table 3): the 5.1 surrounds and the
	 * 7.1 sides; rear centre and the 7.1 backs count 1.0 */
	case SPEAKERS_4POINT1: /* FL FR FC LFE RC */
		if (channels > 3)
			w[3] = 0.0;
		break;
	case SPEAKERS_5POINT1: /* FL FR FC LFE RL RR */
		for (size_t c = 3; c < channels; c++)
			w[c] = c == 3 ? 0.0 : 1.41;
		break;
	case SPEAKERS_7POINT1: /* FL FR FC LFE RL RR SL SR */
		for (size_t c = 3; c < channels; c++)
			w[c] = c == 3 ? 0.0 : c >= 6 ? 1.41 : 1.0;
		break;
	default:
		break;
	}
	return w;
}

QString Lufs(double v, int decimals = 1)
{
	if (!std::isfinite(v) || v < -99.0)
		return QString::fromUtf8("—");
	return QString::number(v, 'f', decimals);
}
} // namespace

/* ---------------------------------------------------------------------------------------- */

LoudnessPanel::LoudnessPanel(QWidget *parent) : QWidget(parent)
{
	config_t *cfg = App()->GetUserConfig();

	auto *vl = new QVBoxLayout(this);
	vl->setContentsMargins(6, 6, 6, 6);
	vl->setSpacing(6);

	auto *hl = new QHBoxLayout;
	hl->setSpacing(6);
	trackBox = new QComboBox;
	for (int i = 1; i <= MAX_AUDIO_MIXES; i++)
		trackBox->addItem(QTStr("Loudness.Track").arg(i));
	trackBox->setToolTip(QTStr("Loudness.TrackTip"));
	targetBox = new QComboBox;
	for (double t : kTargets)
		targetBox->addItem(QTStr(QString("Loudness.Target%1").arg((int)-t).toUtf8().constData()));
	targetBox->setToolTip(QTStr("Loudness.TargetTip"));
	resetButton = new QPushButton(QTStr("Loudness.Reset"));
	resetButton->setToolTip(QTStr("Loudness.ResetTip"));
	autoReset = new QCheckBox(QTStr("Loudness.AutoReset"));
	autoReset->setToolTip(QTStr("Loudness.AutoResetTip"));
	hl->addWidget(trackBox);
	hl->addWidget(targetBox);
	hl->addWidget(resetButton);
	hl->addStretch(1);
	hl->addWidget(autoReset);
	vl->addLayout(hl);

	view = new LoudnessView;
	vl->addWidget(view, 1);

	const int track = (int)config_get_int(cfg, kSection, "LoudnessTrack");
	trackBox->setCurrentIndex(std::clamp(track, 0, MAX_AUDIO_MIXES - 1));
	mix = (size_t)trackBox->currentIndex();
	int targetIdx = 0;
	if (config_has_user_value(cfg, kSection, "LoudnessTarget")) {
		const double t = config_get_double(cfg, kSection, "LoudnessTarget");
		for (int i = 0; i < (int)std::size(kTargets); i++)
			if (std::fabs(kTargets[i] - t) < 0.01)
				targetIdx = i;
	}
	targetBox->setCurrentIndex(targetIdx);
	view->SetTarget(kTargets[targetIdx]);
	autoReset->setChecked(config_has_user_value(cfg, kSection, "LoudnessAutoReset")
				      ? config_get_bool(cfg, kSection, "LoudnessAutoReset")
				      : true);

	connect(trackBox, &QComboBox::currentIndexChanged, this, [this](int i) {
		if (i < 0)
			return;
		const bool was = connected;
		Disconnect();
		mix = (size_t)i;
		if (was)
			Connect();
		SaveSettings();
	});
	connect(targetBox, &QComboBox::currentIndexChanged, this, [this](int i) {
		if (i < 0)
			return;
		view->SetTarget(kTargets[i]);
		SaveSettings();
	});
	connect(resetButton, &QPushButton::clicked, this, &LoudnessPanel::Reset);
	connect(autoReset, &QCheckBox::toggled, this, [this] { SaveSettings(); });

	/* measuring starts on the first tick (only while shown or on air, see Tick) */
	obs_frontend_add_event_callback(FrontendEvent, this);

	connect(&timer, &QTimer::timeout, this, &LoudnessPanel::Tick);
	timer.start(100);
}

LoudnessPanel::~LoudnessPanel()
{
	/* normally done at OBS_FRONTEND_EVENT_EXIT, while the frontend and libobs still run */
	if (!exited)
		obs_frontend_remove_event_callback(FrontendEvent, this);
	if (obs_initialized())
		Disconnect();
}

void LoudnessPanel::SaveSettings()
{
	config_t *cfg = App()->GetUserConfig();
	config_set_int(cfg, kSection, "LoudnessTrack", trackBox->currentIndex());
	config_set_double(cfg, kSection, "LoudnessTarget", kTargets[std::max(0, targetBox->currentIndex())]);
	config_set_bool(cfg, kSection, "LoudnessAutoReset", autoReset->isChecked());
	config_save_safe(cfg, "tmp", nullptr);
}

void LoudnessPanel::Connect()
{
	audio_t *audio = obs_get_audio();
	if (!audio)
		return;
	const struct audio_output_info *info = audio_output_get_info(audio);
	if (!info)
		return;
	/* a new track or audio format starts the measurement again; reconnecting to the same
	 * one (the watchdog below) keeps it */
	if (info->samples_per_sec != configuredRate || info->speakers != configuredSpeakers ||
	    mix != configuredMix) {
		const size_t channels = get_audio_channels(info->speakers);
		meter.Configure(info->samples_per_sec, Weights(info->speakers, channels));
		view->Clear();
		configuredRate = info->samples_per_sec;
		configuredSpeakers = info->speakers;
		configuredMix = mix;
	} else {
		/* same format after a gap (dock hidden, or the watchdog): the window and the filters
		 * must not mix audio from before the gap into the new readings */
		meter.Resume();
	}

	struct audio_convert_info conv = {};
	conv.samples_per_sec = info->samples_per_sec;
	conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
	conv.speakers = info->speakers;
	obs_add_raw_audio_callback(mix, &conv, AudioData, this);
	connected = true;
	packetsSeen = packets.load();
	stalledTicks = 0;
}

void LoudnessPanel::Disconnect()
{
	if (!connected)
		return;
	/* once this returns, the audio thread no longer calls AudioData with `this` */
	obs_remove_raw_audio_callback(mix, AudioData, this);
	connected = false;
}

void LoudnessPanel::AudioData(void *param, size_t, struct audio_data *data)
{
	auto *self = static_cast<LoudnessPanel *>(param);
	if (data && data->frames)
		self->meter.Process(reinterpret_cast<const float *const *>(data->data), data->frames);
	self->packets.fetch_add(1, std::memory_order_relaxed);
}

void LoudnessPanel::FrontendEvent(enum obs_frontend_event event, void *param)
{
	auto *self = static_cast<LoudnessPanel *>(param);
	switch (event) {
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
		/* integrated loudness of the broadcast: from its first second */
		if (self->autoReset->isChecked())
			self->Reset();
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
		/* recording alone (no stream running): measure the recording */
		if (self->autoReset->isChecked() && !obs_frontend_streaming_active())
			self->Reset();
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		obs_frontend_remove_event_callback(FrontendEvent, self);
		self->exited = true;
		self->timer.stop();
		self->Disconnect();
		break;
	default:
		break;
	}
}

void LoudnessPanel::Reset()
{
	meter.Reset();
	view->Clear();
}

void LoudnessPanel::Tick()
{
	/* Measure only while the dock is shown, or while streaming / recording (the integrated
	 * loudness of the broadcast): otherwise the meter's filters and 4x oversampled true peak
	 * would run on the audio thread all session for nothing. */
	const bool wanted = isVisible() || obs_frontend_streaming_active() || obs_frontend_recording_active();
	if (!wanted) {
		Disconnect();
		return;
	}
	if (!connected) {
		Connect();
		if (!connected)
			return;
	}
	/* the audio callback dies with the audio output (sample rate / channel change in the
	 * settings): no packets for a second -> connect again to the current one */
	const uint64_t n = packets.load(std::memory_order_relaxed);
	if (n != packetsSeen) {
		packetsSeen = n;
		stalledTicks = 0;
	} else if (++stalledTicks >= 10) {
		stalledTicks = 0;
		Disconnect();
		Connect();
	}
	view->Push(meter.Read());
}

/* ---------------------------------------------------------------------------------------- */

LoudnessView::LoudnessView(QWidget *parent) : QWidget(parent)
{
	histS.assign(kHistory, -HUGE_VALF);
	histM.assign(kHistory, -HUGE_VALF);
	setAttribute(Qt::WA_OpaquePaintEvent);
}

void LoudnessView::SetTarget(double lufs)
{
	target = lufs;
	update();
}

void LoudnessView::Clear()
{
	cur = LoudnessMeter::Values();
	tpHold = -HUGE_VAL;
	std::fill(histS.begin(), histS.end(), -HUGE_VALF);
	std::fill(histM.begin(), histM.end(), -HUGE_VALF);
	histPos = histCount = 0;
	update();
}

void LoudnessView::Push(const LoudnessMeter::Values &v)
{
	cur = v;
	const qint64 now = QDateTime::currentMSecsSinceEpoch();
	if (v.truePeak >= tpHold || now - tpHoldTime > 2000) {
		tpHold = v.truePeak;
		tpHoldTime = now;
	}
	histS[histPos] = (float)v.shortTerm;
	histM[histPos] = (float)v.momentary;
	histPos = (histPos + 1) % kHistory;
	histCount = std::min(histCount + 1, kHistory);
	update();
}

void LoudnessView::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing, true);
	const QRect r = rect();
	p.fillRect(r, QColor(0x14, 0x16, 0x19));

	const QColor dim(0x8c, 0x93, 0x9b), text(0xe8, 0xe4, 0xd8);
	const QColor green(0x7d, 0xff, 0x8a), amber(0xff, 0xc2, 0x3d), red(0xff, 0x5a, 0x3c);
	/* colour of a loudness value against the target: within 1 LU green, over amber/red */
	auto lufsColor = [&](double v) {
		if (!std::isfinite(v))
			return dim;
		const double d = v - target;
		if (d > 2.0)
			return red;
		if (d > 1.0)
			return amber;
		if (d >= -1.0)
			return green;
		return text;
	};

	/* three tiles: momentary, short-term, integrated */
	const int pad = 6;
	const int tileH = std::clamp(r.height() / 3, 54, 86);
	const int tileW = (r.width() - pad * 4) / 3;
	struct Tile {
		const char *label;
		double value;
	} tiles[3] = {{"Loudness.Momentary", cur.momentary},
		      {"Loudness.ShortTerm", cur.shortTerm},
		      {"Loudness.Integrated", cur.integrated}};
	for (int i = 0; i < 3; i++) {
		const QRect t(pad + i * (tileW + pad), pad, tileW, tileH);
		p.setPen(QColor(0x2b, 0x30, 0x36));
		p.setBrush(QColor(0x0b, 0x0c, 0x0e));
		p.drawRoundedRect(QRectF(t).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
		p.setPen(dim);
		p.setFont(Console::LabelFont(std::max(10, tileH / 6), 700));
		p.drawText(t.adjusted(6, 3, -6, 0), Qt::AlignLeft | Qt::AlignTop, QTStr(tiles[i].label));
		p.setFont(Console::LabelFont(std::max(18, tileH / 2), 700));
		p.setPen(lufsColor(tiles[i].value));
		p.drawText(t.adjusted(4, tileH / 5, -6, -2), Qt::AlignRight | Qt::AlignVCenter, Lufs(tiles[i].value));
		if (i == 2) { /* the unit once, on the integrated tile */
			p.setPen(dim);
			p.setFont(Console::LabelFont(std::max(9, tileH / 7), 700));
			p.drawText(t.adjusted(6, 0, -6, -3), Qt::AlignLeft | Qt::AlignBottom, "LUFS");
		}
	}

	/* stats line */
	const int lineY = pad * 2 + tileH;
	const int lineH = std::max(16, tileH / 4);
	const QRect line(pad, lineY, r.width() - pad * 2, lineH);
	p.setFont(Console::LabelFont(std::max(11, lineH - 4), 700));
	const int secs = (int)cur.seconds;
	const QString time = QString("%1:%2:%3")
				     .arg(secs / 3600)
				     .arg((secs / 60) % 60, 2, 10, QChar('0'))
				     .arg(secs % 60, 2, 10, QChar('0'));
	struct Stat {
		QString label, value;
		QColor color;
	} stats[] = {
		{"LRA", std::isfinite(cur.integrated) ? QString::number(cur.range, 'f', 1) + " LU" : QString::fromUtf8("—"),
		 text},
		{"TP", Lufs(tpHold), tpHold > -1.0 ? red : text},
		{QTStr("Loudness.TpMax"), Lufs(cur.truePeakMax) + " dBTP", cur.truePeakMax > -1.0 ? red : text},
		{QTStr("Loudness.Time"), time, text},
	};
	const int n = (int)std::size(stats);
	const int sw = line.width() / n;
	for (int i = 0; i < n; i++) {
		const QRect s(line.left() + i * sw, line.top(), sw, line.height());
		const QFontMetrics fm(p.font());
		p.setPen(dim);
		p.drawText(s, Qt::AlignLeft | Qt::AlignVCenter, stats[i].label);
		p.setPen(stats[i].color);
		p.drawText(s.adjusted(fm.horizontalAdvance(stats[i].label) + 4, 0, -4, 0),
			   Qt::AlignLeft | Qt::AlignVCenter, stats[i].value);
	}

	/* history: short-term (line) and momentary (faint), last 2 minutes, -60 .. 0 LUFS */
	const QRect g(pad + 26, lineY + lineH + pad, r.width() - pad * 2 - 26, r.bottom() - (lineY + lineH + pad) - pad);
	if (g.height() < 24)
		return;
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(0x0b, 0x0c, 0x0e));
	p.drawRect(g);
	constexpr double top = 0.0, bottom = -60.0;
	auto yOf = [&](double v) {
		v = std::clamp(v, bottom, top);
		return g.top() + (top - v) / (top - bottom) * g.height();
	};
	p.setFont(Console::LabelFont(10, 700));
	for (int db = 0; db >= -60; db -= 10) {
		const double y = yOf(db);
		p.setPen(QColor(0x22, 0x26, 0x2b));
		p.drawLine(QPointF(g.left(), y), QPointF(g.right(), y));
		p.setPen(dim);
		p.drawText(QRectF(pad, y - 7, 22, 14), Qt::AlignRight | Qt::AlignVCenter, QString::number(db));
	}
	/* target band +-1 LU and the target line */
	p.fillRect(QRectF(g.left(), yOf(target + 1.0), g.width(), yOf(target - 1.0) - yOf(target + 1.0)),
		   QColor(0x7d, 0xff, 0x8a, 28));
	p.setPen(QPen(QColor(0x7d, 0xff, 0x8a, 150), 1, Qt::DashLine));
	p.drawLine(QPointF(g.left(), yOf(target)), QPointF(g.right(), yOf(target)));

	auto drawHist = [&](const std::vector<float> &h, const QColor &c, qreal w) {
		QPainterPath path;
		bool open = false;
		const double dx = (double)g.width() / (kHistory - 1);
		for (int i = 0; i < histCount; i++) {
			const int idx = (histPos - histCount + i + kHistory) % kHistory;
			const float v = h[idx];
			const double x = g.right() - (histCount - 1 - i) * dx;
			if (!std::isfinite(v) || v < bottom) {
				open = false;
				continue;
			}
			const QPointF pt(x, yOf(v));
			if (open)
				path.lineTo(pt);
			else
				path.moveTo(pt);
			open = true;
		}
		p.setPen(QPen(c, w));
		p.setBrush(Qt::NoBrush);
		p.drawPath(path);
	};
	p.save();
	p.setClipRect(g);
	drawHist(histM, QColor(0x8c, 0x93, 0x9b, 110), 1.0);
	drawHist(histS, QColor(0xff, 0xc2, 0x3d), 1.6);
	p.restore();

	/* legend */
	p.setFont(Console::LabelFont(10, 700));
	p.setPen(QColor(0xff, 0xc2, 0x3d));
	p.drawText(g.adjusted(4, 2, -4, 0), Qt::AlignRight | Qt::AlignTop, QTStr("Loudness.LegendS"));
	p.setPen(dim);
	p.drawText(g.adjusted(4, 2, -4, 0), Qt::AlignLeft | Qt::AlignTop, QTStr("Loudness.LegendM"));
}
