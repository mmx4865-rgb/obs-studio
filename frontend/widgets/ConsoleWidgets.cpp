/******************************************************************************
    StudioPulse "vintage console" mixer parts.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "ConsoleWidgets.hpp"

#include <algorithm>
#include "VolumeMeter.hpp" /* FADER_PRECISION */
#include "OBSBasic.hpp"

#include <OBSApp.hpp>

#include <util/config-file.h>
#include <util/platform.h>

#include <QDateTime>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QPainterPath>
#include <QRadialGradient>
#include <QSignalBlocker>
#include <QWheelEvent>

#include <cmath>

#include "moc_ConsoleWidgets.cpp"

/* ------------------------------------------------------------------------------------------ */
/* law, colours, fonts                                                                        */

namespace Console {

/* +12 dB at the top, as on a DAW fader (0 dB a little below) */
static const double kPts[][2] = {{kMaxDb, 1.0}, {6, .92},   {0, .84},   {-5, .73}, {-10, .62},
				 {-20, .44},    {-30, .30}, {-40, .18}, {-60, .05}};
static constexpr int kN = sizeof(kPts) / sizeof(kPts[0]);

double DbToPos(double db)
{
	if (std::isnan(db)) /* a broken filter's output must not show as full scale */
		return 0.0;
	if (std::isinf(db) && db < 0)
		return 0.0;
	if (db >= kMaxDb)
		return 1.0;
	if (db <= -60.0)
		return std::max(0.0, .05 * (1.0 - (-60.0 - db) / 30.0));
	for (int i = 0; i < kN - 1; i++) {
		const double d0 = kPts[i][0], p0 = kPts[i][1], d1 = kPts[i + 1][0], p1 = kPts[i + 1][1];
		if (db <= d0 && db >= d1)
			return p1 + (db - d1) / (d0 - d1) * (p0 - p1);
	}
	return 1.0;
}

double PosToDb(double p)
{
	if (p <= 0.004)
		return -INFINITY;
	if (p < .05)
		return -60.0 - (1.0 - p / .05) * 30.0;
	if (p >= 1.0)
		return kMaxDb;
	for (int i = 0; i < kN - 1; i++) {
		const double d0 = kPts[i][0], p0 = kPts[i][1], d1 = kPts[i + 1][0], p1 = kPts[i + 1][1];
		if (p <= p0 && p >= p1)
			return d1 + (p - p1) / (p0 - p1) * (d0 - d1);
	}
	return 0.0;
}

QString ScaleText(double db)
{
	if (std::isinf(db))
		return QString::fromUtf8("\u221e");
	return (db > 0.0 ? QStringLiteral("+") : QString()) + QString::number((int)std::abs(db));
}

QString FormatDb(double db)
{
	if (std::isinf(db) || db < -90.0)
		return QString::fromUtf8("-∞");
	if (std::abs(db) < 0.05)
		return "0.0";
	return (db > 0.0 ? QStringLiteral("+") : QString()) + QString::number(db, 'f', 1);
}

static bool g_modern = false;
static bool g_vintage = false;
static bool g_desk = false;
static bool g_burgundy = false;

bool Modern()
{
	return g_modern;
}

bool Vintage()
{
	return g_vintage;
}

bool Desk()
{
	return g_desk;
}

bool Burgundy()
{
	return g_burgundy;
}

void SetSkin(bool vintage, bool modern, bool desk, bool burgundy)
{
	modern = modern || burgundy;
	desk = desk && !modern;
	if (vintage == g_vintage && modern == g_modern && desk == g_desk && burgundy == g_burgundy)
		return;
	g_vintage = vintage;
	g_modern = modern;
	g_desk = desk;
	g_burgundy = burgundy;
	emit ConsoleBus::Get()->SkinChanged();
}

QColor Accent()
{
	return g_burgundy ? QColor(0xa8, 0x41, 0x5b) : QColor(0x4c, 0x9d, 0xff);
}

QColor AccentText()
{
	return g_burgundy ? QColor(0xe0, 0x7a, 0x93) : Accent();
}

QColor AccentInk()
{
	return g_burgundy ? QColor(0xff, 0xff, 0xff) : QColor(0x08, 0x14, 0x22);
}

QColor Warm(const QColor &c)
{
	if (!g_burgundy)
		return c;
	const int lo = std::min({c.red(), c.green(), c.blue()}), hi = std::max({c.red(), c.green(), c.blue()});
	if (hi - lo > 24) /* a real colour, not a grey */
		return c;
	const int l = (c.red() + c.green() + c.blue()) / 3;
	const int d = l < 0x30 ? 4 : 7;
	return QColor(std::clamp(l + d, 0, 255), std::clamp(l - d / 2 - 1, 0, 255), std::clamp(l - d / 2 + 1, 0, 255),
		      c.alpha());
}

QString WarmSheet(const QString &sheet)
{
	if (!g_burgundy)
		return sheet;
	static const QRegularExpression hex(QStringLiteral("#([0-9a-fA-F]{6})\\b"));
	QString out;
	qsizetype at = 0;
	for (auto it = hex.globalMatch(sheet); it.hasNext();) {
		const QRegularExpressionMatch m = it.next();
		out += sheet.mid(at, m.capturedStart() - at);
		out += Warm(QColor(m.captured(0))).name();
		at = m.capturedEnd();
	}
	return out + sheet.mid(at);
}

QString SkinTitle()
{
	return g_burgundy ? QStringLiteral("BURGUNDY DAW") : g_modern ? QStringLiteral("MODERN DAW") : g_desk ? QStringLiteral("STUDIO DESK") : QStringLiteral("VINTAGE CONSOLE");
}

QColor StripTop()
{
	return g_burgundy ? QColor(0x3a, 0x30, 0x32) : g_modern ? QColor(0x2a, 0x2b, 0x2f) : g_desk ? QColor(0x4e, 0x4e, 0x4c) : QColor(0x23, 0x2d, 0x33);
}

QColor StripBottom()
{
	return g_burgundy ? QColor(0x2c, 0x24, 0x26) : g_modern ? QColor(0x24, 0x25, 0x29) : g_desk ? QColor(0x3b, 0x3b, 0x39) : QColor(0x18, 0x20, 0x26);
}

QColor StripInk()
{
	return g_desk ? QColor(0xd2, 0xd1, 0xcb) : Warm(QColor(0x8a, 0x94, 0x9a));
}

QColor InkOn(const QColor &band)
{
	const double l = 0.299 * band.redF() + 0.587 * band.greenF() + 0.114 * band.blueF();
	return l > 0.62 ? Warm(QColor(0x12, 0x13, 0x15)) : Warm(QColor(0xf4, 0xf5, 0xf7));
}

/* modern meter zones: green below -18 dB, yellow to -6 dB, red above */
static QColor ModernZone(double db, bool lit, bool grey)
{
	if (grey)
		return lit ? (db >= -6.0 ? Warm(QColor(0xc4, 0xc7, 0xcc)) : Warm(QColor(0x8e, 0x92, 0x99))) : Warm(QColor(0x1b, 0x1c, 0x1f));
	if (db >= -6.0)
		return lit ? QColor(0xff, 0x52, 0x52) : QColor(0x2e, 0x1b, 0x1b);
	if (db >= -18.0)
		return lit ? QColor(0xf2, 0xc9, 0x4c) : QColor(0x2a, 0x27, 0x1a);
	return lit ? QColor(0x47, 0xd1, 0x6c) : Warm(QColor(0x1a, 0x26, 0x1e));
}

static QColor Seg(double db, bool lit, bool grey = false)
{
	if (grey) /* muted: the level still shows (is anything coming in?), in greys */
		return db >= -9.0    ? (lit ? Warm(QColor(0xc4, 0xc7, 0xcc)) : Warm(QColor(0x24, 0x25, 0x28)))
		       : db >= -20.0 ? (lit ? Warm(QColor(0x9c, 0xa0, 0xa6)) : Warm(QColor(0x1f, 0x20, 0x23)))
				     : (lit ? Warm(QColor(0x76, 0x7a, 0x80)) : Warm(QColor(0x1a, 0x1b, 0x1e)));
	if (db >= -9.0)
		return lit ? QColor(0xff, 0x5a, 0x3c) : QColor(0x3a, 0x17, 0x12);
	if (db >= -20.0)
		return lit ? QColor(0xff, 0xc2, 0x3d) : QColor(0x3a, 0x2c, 0x10);
	return lit ? QColor(0x7d, 0xff, 0x8a) : QColor(0x12, 0x30, 0x1a);
}

void PaintLedMeter(QPainter &p, const QRect &r, int n, const float *level, const float *peak, Qt::Orientation o,
		   bool dim)
{
	/* Drawn in device pixels: with display scaling (125 %, 150 % ...) or the mixer zoom, a 3 px
	 * pitch in logical pixels lands on fractions of a pixel and the segments come out uneven
	 * (thick and thin stripes). Here every segment gets the same whole number of pixels. */
	const qreal dpr = p.device() ? p.device()->devicePixelRatioF() : 1.0;
	const QTransform wt = p.worldTransform();
	const qreal sc = std::max<qreal>(0.25, std::sqrt(std::abs(wt.determinant()))) * dpr; /* logical -> device */
	const QRectF dr = wt.mapRect(QRectF(r));
	const int x0 = (int)std::lround(dr.left() * dpr), y0 = (int)std::lround(dr.top() * dpr);
	const QRect R(x0, y0, (int)std::lround(dr.right() * dpr) - x0, (int)std::lround(dr.bottom() * dpr) - y0);

	p.save();
	p.resetTransform();
	p.scale(1.0 / dpr, 1.0 / dpr);
	p.setRenderHint(QPainter::Antialiasing, false);
	p.fillRect(R, g_modern ? Warm(QColor(0x0e, 0x0f, 0x11)) : Warm(QColor(0x07, 0x08, 0x0a)));
	if (n < 1) {
		p.restore();
		return;
	}
	const bool horiz = o == Qt::Horizontal;
	if (g_modern) {
		/* flat bars: the zones as a dim track, the level lit over it, a 2 px peak hold line */
		const int along = horiz ? R.width() : R.height();
		const int across = horiz ? R.height() : R.width();
		const int pad = std::max(1, (int)std::lround(sc)), gap = std::max(1, (int)std::lround(sc));
		const int bw = std::max(1, (across - pad * 2 - gap * (n - 1)) / n);
		const int len = std::max(1, along - pad * 2);
		const double zones[][2] = {{-INFINITY, -18.0}, {-18.0, -6.0}, {-6.0, kMaxDb}};
		auto bar = [&](int c, int a0, int a1, const QColor &col) {
			if (a1 <= a0)
				return;
			const int b = pad + c * (bw + gap);
			p.fillRect(horiz ? QRect(R.left() + pad + a0, R.top() + b, a1 - a0, bw)
					 : QRect(R.left() + b, R.top() + R.height() - pad - a1, bw, a1 - a0),
				   col);
		};
		for (int c = 0; c < n; c++) {
			const int lit = (int)std::lround(DbToPos(level[c]) * len);
			for (const auto &zn : zones) {
				const int z0 = (int)std::lround(DbToPos(zn[0]) * len);
				const int z1 = (int)std::lround(DbToPos(zn[1]) * len);
				const double mid = std::isinf(zn[0]) ? -30.0 : (zn[0] + zn[1]) / 2;
				bar(c, z0, z1, ModernZone(mid, false, dim));
				bar(c, z0, std::min(z1, lit), ModernZone(mid, true, dim));
			}
			const double pp = DbToPos(peak[c]);
			if (pp > 0.02) {
				const int pk = (int)std::lround(pp * len);
				const int h = std::max(1, (int)std::lround(2 * sc));
				bar(c, std::max(0, pk - h), pk, ModernZone(peak[c], true, dim));
			}
		}
		p.restore();
		return;
	}
	const int along = horiz ? R.width() : R.height();
	const int across = horiz ? R.height() : R.width();
	const int pad = std::max(1, (int)std::lround(sc)), gap = std::max(1, (int)std::lround(sc));
	const int seg = std::max(2, (int)std::lround(3 * sc));          /* pitch */
	const int lit_px = seg - std::max(1, (int)std::lround(sc));       /* lit part, then the gap */
	const int bw = std::max(1, (across - pad * 2 - gap * (n - 1)) / n);
	const int segN = std::max(1, (along - pad * 2) / seg);
	/* centre the column of segments along the track */
	const int lead = pad + ((along - pad * 2) - segN * seg) / 2;
	for (int c = 0; c < n; c++) {
		const double lp = DbToPos(level[c]);
		const double pp = DbToPos(peak[c]);
		const int pk = std::min(segN - 1, (int)std::floor(pp * segN));
		for (int i = 0; i < segN; i++) {
			const double db = PosToDb((i + .5) / segN);
			const bool lit = (i + 1) / double(segN) <= lp + 0.0001 || (i == pk && pp > 0.02);
			const int a = lead + i * seg, b = pad + c * (bw + gap);
			QRect s = horiz ? QRect(R.left() + a, R.top() + b, lit_px, bw)
					: QRect(R.left() + b, R.top() + R.height() - a - lit_px, bw, lit_px);
			p.fillRect(s, Seg(db, lit, dim));
		}
	}
	p.restore();
}

QString LangMode()
{
	const char *m = config_get_string(App()->GetUserConfig(), "StudioPulse", "LangMode");
	return m && *m ? QString::fromUtf8(m) : QString("mix");
}

QString Engrave(const char *key)
{
	if (LangMode() == "ko")
		return QTStr((QString(key) + ".Ko").toUtf8().constData());
	return QTStr(key);
}

QFont LabelFont(qreal px, int weight)
{
	QFont f("Barlow Condensed");
	f.setPixelSize(std::max(1, (int)std::round(px)));
	f.setWeight(QFont::Weight(weight));
	return f;
}

QFont MonoFont(qreal px, int weight)
{
	QFont f("IBM Plex Mono");
	f.setStyleHint(QFont::Monospace);
	f.setPixelSize(std::max(1, (int)std::round(px)));
	f.setWeight(QFont::Weight(weight));
	return f;
}

/* fader slot + ticks + metal cap */
static void PaintFader(QPainter &p, const QRect &r, Qt::Orientation o, double pos, bool master, bool drag,
		       double zoom = 1.0)
{
	p.setRenderHint(QPainter::Antialiasing, true);
	const bool horiz = o == Qt::Horizontal;
	const int kp = TrackPad(o, zoom);
	if (g_modern) {
		/* thin groove, small ticks, a flat light cap with a dark line (master: red line) */
		const QRectF groove = horiz ? QRectF(r.left() + kp, r.center().y() - 1.5, r.width() - 2 * kp, 3)
					    : QRectF(r.center().x() - 1.5, r.top() + kp, 3, r.height() - 2 * kp);
		p.setPen(Qt::NoPen);
		p.setBrush(Warm(QColor(0x0b, 0x0c, 0x0e)));
		p.drawRoundedRect(groove, 1.5, 1.5);
		p.setRenderHint(QPainter::Antialiasing, false);
		for (double d : {kMaxDb, 6.0, 0.0, -5.0, -10.0, -20.0, -30.0, -40.0}) {
			const double t = DbToPos(d);
			p.setPen(QColor(255, 255, 255, d == 0.0 ? 110 : 40));
			if (horiz) {
				const int x = r.left() + kp + (int)std::round(t * (r.width() - 2 * kp));
				p.drawLine(x, r.top() + 2, x, r.top() + 5);
			} else {
				const int y = r.top() + kp + (int)std::round((1.0 - t) * (r.height() - 2 * kp));
				p.drawLine(r.left() + 2, y, r.left() + 5, y);
			}
		}
		p.setRenderHint(QPainter::Antialiasing, true);
		const int cw = horiz ? 16 : std::min(r.width() - 6, (int)std::lround((master ? 30 : 24) * zoom));
		const int ch = horiz ? std::min(r.height() - 2, 30)
				     : std::clamp(r.height() / 4, (int)std::lround(14 * zoom), (int)std::lround(30 * zoom));
		QRectF cap;
		if (horiz) {
			const double x = r.left() + kp + pos * (r.width() - 2 * kp);
			cap = QRectF(x - ch / 2.0, r.center().y() - cw / 2.0 + 0.5, ch, cw);
		} else {
			const double y = r.top() + kp + (1.0 - pos) * (r.height() - 2 * kp);
			cap = QRectF(r.center().x() - cw / 2.0 + 0.5, y - ch / 2.0, cw, ch);
		}
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 90));
		p.drawRoundedRect(cap.translated(0, 2), 3, 3);
		QLinearGradient g(cap.topLeft(), cap.bottomLeft());
		const int lift = drag ? 16 : 0;
		g.setColorAt(0.0, QColor(std::min(255, 0xd8 + lift), std::min(255, 0xdb + lift), std::min(255, 0xe0 + lift)));
		g.setColorAt(1.0, QColor(0xa9 + lift, 0xad + lift, 0xb4 + lift));
		p.setBrush(g);
		p.setPen(QPen(Warm(QColor(0x0d, 0x0e, 0x10)), 1));
		p.drawRoundedRect(cap, 3, 3);
		const QColor line = master ? QColor(0xff, 0x52, 0x52) : Warm(QColor(0x2a, 0x2c, 0x30));
		const QRectF cl = horiz ? QRectF(cap.center().x() - 1, cap.top() + 3, 2, cap.height() - 6)
					: QRectF(cap.left() + 3, cap.center().y() - 1, cap.width() - 6, 2);
		p.fillRect(cl, line);
		p.setBrush(Qt::NoBrush);
		return;
	}
	if (g_desk) {
		/* black slot cut into the metal panel, engraved ticks, a ribbed silver cap */
		const QRect slot = horiz ? QRect(r.left() + kp, r.center().y() - 2, r.width() - 2 * kp, 4)
					 : QRect(r.center().x() - 2, r.top() + kp, 4, r.height() - 2 * kp);
		p.setRenderHint(QPainter::Antialiasing, false);
		p.fillRect(slot, Warm(QColor(0x0a, 0x0a, 0x0b)));
		p.setPen(QColor(255, 255, 255, 40));
		if (horiz)
			p.drawLine(slot.bottomLeft() + QPoint(0, 1), slot.bottomRight() + QPoint(0, 1));
		else
			p.drawLine(slot.topRight() + QPoint(1, 0), slot.bottomRight() + QPoint(1, 0));
		for (double d : {kMaxDb, 6.0, 0.0, -5.0, -10.0, -20.0, -30.0, -40.0}) {
			const double t = DbToPos(d);
			p.setPen(QColor(0xd8, 0xd8, 0xd2, d == 0.0 ? 230 : 120));
			if (horiz) {
				const int x = r.left() + kp + (int)std::round(t * (r.width() - 2 * kp));
				p.drawLine(x, r.top() + 2, x, r.top() + 5);
				p.drawLine(x, r.bottom() - 5, x, r.bottom() - 2);
			} else {
				const int y = r.top() + kp + (int)std::round((1.0 - t) * (r.height() - 2 * kp));
				p.drawLine(r.left() + 2, y, r.left() + 6, y);
				p.drawLine(r.right() - 6, y, r.right() - 2, y);
			}
		}
		p.setRenderHint(QPainter::Antialiasing, true);
		const int cw = horiz ? 18 : std::min(r.width() - 4, (int)std::lround((master ? 32 : 26) * zoom));
		const int ch = horiz ? std::min(r.height() - 2, 34)
				     : std::clamp(r.height() / 3, (int)std::lround(18 * zoom), (int)std::lround(38 * zoom));
		QRectF cap;
		if (horiz) {
			const double x = r.left() + kp + pos * (r.width() - 2 * kp);
			cap = QRectF(x - ch / 2.0, r.center().y() - cw / 2.0 + 0.5, ch, cw);
		} else {
			const double y = r.top() + kp + (1.0 - pos) * (r.height() - 2 * kp);
			cap = QRectF(r.center().x() - cw / 2.0 + 0.5, y - ch / 2.0, cw, ch);
		}
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0, 0, 0, 80));
		p.drawRoundedRect(cap.translated(1, 3), 2, 2);
		/* brushed silver body, lit from above */
		QLinearGradient g(cap.topLeft(), horiz ? cap.topRight() : cap.bottomLeft());
		const int lift = drag ? 14 : 0;
		g.setColorAt(0.0, QColor(0xe8, 0xe8, 0xe4));
		g.setColorAt(0.5, QColor(0xb4 + lift, 0xb4 + lift, 0xb0 + lift));
		g.setColorAt(1.0, QColor(0x86 + lift, 0x86 + lift, 0x82 + lift));
		p.setBrush(g);
		p.setPen(QPen(QColor(0x14, 0x14, 0x13), 1));
		p.drawRoundedRect(cap, 2, 2);
		/* grip ribs across the cap, the middle one marks the position */
		p.setRenderHint(QPainter::Antialiasing, false);
		const int ribs = 7;
		for (int i = 0; i < ribs; i++) {
			const double f = (i + 1.0) / (ribs + 1.0);
			const bool mid = i == ribs / 2;
			if (horiz) {
				const int x = (int)std::round(cap.left() + f * cap.width());
				p.setPen(mid ? (master ? QColor(0xe0, 0x35, 0x2a) : QColor(0x1a, 0x1a, 0x19)) : QColor(0x4a, 0x4a, 0x47));
				p.drawLine(x, (int)cap.top() + 3, x, (int)cap.bottom() - 3);
				if (!mid) {
					p.setPen(QColor(255, 255, 255, 170));
					p.drawLine(x + 1, (int)cap.top() + 3, x + 1, (int)cap.bottom() - 3);
				}
			} else {
				const int y = (int)std::round(cap.top() + f * cap.height());
				p.setPen(mid ? (master ? QColor(0xe0, 0x35, 0x2a) : QColor(0x1a, 0x1a, 0x19)) : QColor(0x4a, 0x4a, 0x47));
				p.drawLine((int)cap.left() + 3, y, (int)cap.right() - 3, y);
				if (mid)
					p.drawLine((int)cap.left() + 3, y + 1, (int)cap.right() - 3, y + 1);
				else {
					p.setPen(QColor(255, 255, 255, 170));
					p.drawLine((int)cap.left() + 3, y + 1, (int)cap.right() - 3, y + 1);
				}
			}
		}
		p.setRenderHint(QPainter::Antialiasing, true);
		p.setBrush(Qt::NoBrush);
		return;
	}
	/* slot */
	QRect slot = horiz ? QRect(r.left() + kp, r.center().y() - 2, r.width() - 2 * kp, 4)
			   : QRect(r.center().x() - 2, r.top() + kp, 4, r.height() - 2 * kp);
	p.fillRect(slot, Warm(QColor(0x05, 0x05, 0x06)));
	p.setPen(QColor(255, 255, 255, 30));
	if (horiz)
		p.drawLine(slot.bottomLeft() + QPoint(0, 1), slot.bottomRight() + QPoint(0, 1));
	else
		p.drawLine(slot.topRight() + QPoint(1, 0), slot.bottomRight() + QPoint(1, 0));
	/* ticks at the scale marks */
	for (double d : {kMaxDb, 6.0, 0.0, -5.0, -10.0, -20.0, -30.0, -40.0}) {
		const double t = DbToPos(d);
		p.setPen(QColor(255, 255, 255, d == 0.0 ? 90 : 31));
		if (horiz) {
			const int x = r.left() + kp + (int)std::round(t * (r.width() - 2 * kp));
			p.drawLine(x, r.top() + 2, x, r.bottom() - 2);
		} else {
			const int y = r.top() + kp + (int)std::round((1.0 - t) * (r.height() - 2 * kp));
			p.drawLine(r.left() + 3, y, r.right() - 3, y);
		}
	}
	/* cap */
	const int cw = horiz ? 18 : std::min(r.width() - 4, (int)std::lround((master ? 34 : 28) * zoom));
	const int ch = horiz ? std::min(r.height() - 2, 36)
			     : std::clamp(r.height() / 3, (int)std::lround(18 * zoom), (int)std::lround(42 * zoom));
	QRectF cap;
	if (horiz) {
		const double x = r.left() + kp + pos * (r.width() - 2 * kp);
		cap = QRectF(x - ch / 2.0, r.center().y() - cw / 2.0 + 0.5, ch, cw);
	} else {
		const double y = r.top() + kp + (1.0 - pos) * (r.height() - 2 * kp);
		cap = QRectF(r.center().x() - cw / 2.0 + 0.5, y - ch / 2.0, cw, ch);
	}
	/* drop shadow */
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(0, 0, 0, 120));
	p.drawRoundedRect(cap.translated(0, 4).adjusted(1, 2, -1, 2), 3, 3);
	QLinearGradient g(horiz ? cap.topLeft() : cap.topLeft(), horiz ? cap.bottomLeft() : cap.topRight());
	const int lift = drag ? 18 : 0;
	g.setColorAt(0.0, QColor(0x26 + lift, 0x28 + lift, 0x2b + lift));
	g.setColorAt(0.3, QColor(0x4b + lift, 0x4f + lift, 0x54 + lift));
	g.setColorAt(0.7, QColor(0x3b + lift, 0x3e + lift, 0x42 + lift));
	g.setColorAt(1.0, QColor(0x1d + lift, 0x1f + lift, 0x21 + lift));
	p.setBrush(g);
	p.setPen(QPen(QColor(0, 0, 0), 1));
	p.drawRoundedRect(cap, 3, 3);
	/* ribs */
	p.setRenderHint(QPainter::Antialiasing, false);
	const QRect ci = cap.toRect().adjusted(2, 2, -2, -2);
	if (horiz) {
		for (int x = ci.left() + 2; x < ci.right() - 1; x += 5) {
			p.setPen(QColor(0, 0, 0, 90));
			p.drawLine(x, ci.top(), x, ci.bottom());
			p.setPen(QColor(255, 255, 255, 20));
			p.drawLine(x + 1, ci.top(), x + 1, ci.bottom());
		}
	} else {
		for (int y = ci.top() + 2; y < ci.bottom() - 1; y += 5) {
			p.setPen(QColor(0, 0, 0, 90));
			p.drawLine(ci.left(), y, ci.right(), y);
			p.setPen(QColor(255, 255, 255, 20));
			p.drawLine(ci.left(), y + 1, ci.right(), y + 1);
		}
	}
	/* centre line: ivory (master: red with a glow) */
	const QColor line = master ? QColor(0xf1, 0x45, 0x3b) : QColor(0xeb, 0xe1, 0xc8);
	QRectF cl = horiz ? QRectF(cap.center().x() - 1, cap.top() + 2, 2, cap.height() - 4)
			  : QRectF(cap.left() + 2, cap.center().y() - 1, cap.width() - 4, 2);
	if (master) {
		QColor glow = line;
		glow.setAlpha(80);
		p.fillRect(cl.adjusted(horiz ? -2 : 0, horiz ? 0 : -2, horiz ? 2 : 0, horiz ? 0 : 2), glow);
	}
	p.fillRect(cl, line);
	p.setBrush(Qt::NoBrush);
}

} // namespace Console

using namespace Console;

ConsoleBus *ConsoleBus::Get()
{
	static ConsoleBus bus;
	return &bus;
}

void ConsoleBus::ClearAllSolos()
{
	obs_enum_all_sources(
		[](void *, obs_source_t *s) {
			if (obs_source_get_monitor_solo(s))
				obs_source_set_monitor_solo(s, false);
			return true;
		},
		nullptr);
	emit Get()->SoloChanged();
}

static double g_zoom = 1.0;

double Console::Zoom()
{
	return g_zoom;
}

void Console::UpdateZoom(QWidget *body, bool vertical)
{
	double z = 1.0;
	if (vertical && body) {
		body->setProperty("consoleVertical", true);
		z = std::clamp(body->height() / double(kFullMixerHeight), kMinZoom, 1.0);
		z = std::round(z * 60.0) / 60.0; /* steps: no relayout for every pixel */
	} else if (body) {
		body->setProperty("consoleVertical", false);
	}
	if (std::abs(z - g_zoom) < 1e-6)
		return;
	g_zoom = z;
	emit ConsoleBus::Get()->ZoomChanged();
}

bool ConsoleBus::eventFilter(QObject *obj, QEvent *event)
{
	if (event->type() == QEvent::Resize) {
		/* the mixer body: zoom follows its height */
		if (obj->isWidgetType() && obj->property("consoleVertical").isValid())
			UpdateZoom(static_cast<QWidget *>(obj), obj->property("consoleVertical").toBool());
		return false;
	}
	if (event->type() == QEvent::MouseButtonPress && obs_monitor_solo_active() &&
	    !obj->property("consoleVertical").isValid()) { /* the SOLO lamp, not the mixer body */
		ClearAllSolos();
		return true;
	}
	return false;
}

/* ------------------------------------------------------------------------------------------ */
/* scale                                                                                      */

ConsoleScale::ConsoleScale(Qt::Orientation o, QWidget *parent) : QWidget(parent), orient(o)
{
	setAttribute(Qt::WA_TransparentForMouseEvents);
	if (o == Qt::Vertical)
		setFixedWidth(20);
	else
		setFixedHeight(11);
}

QSize ConsoleScale::sizeHint() const
{
	return orient == Qt::Vertical ? QSize(20, 120) : QSize(160, 11);
}

void ConsoleScale::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::TextAntialiasing);
	p.setFont(LabelFont(orient == Qt::Vertical ? 10 * Zoom() : 9.5, 600));
	const int lh = orient == Qt::Vertical ? Zi(14) : 14;
	p.setPen(g_modern ? Warm(QColor(0x80, 0x84, 0x8c)) : g_desk ? QColor(0x6c, 0xcf, 0x6c) : QColor(0xa9, 0xa4, 0x9b));
	const int kp = TrackPad(orient, orient == Qt::Vertical ? Zoom() : 1.0);
	const double marks[] = {kMaxDb, 0, -5, -10, -20, -30, -40, -INFINITY};
	for (double d : marks) {
		const double t = DbToPos(d);
		const QString s = ScaleText(d);
		if (orient == Qt::Vertical) {
			const int y = kp + (int)std::round((1.0 - t) * (height() - 2 * kp));
			p.drawText(QRect(0, y - lh / 2, width() - 2, lh), Qt::AlignRight | Qt::AlignVCenter, s);
		} else {
			const int x = kp + (int)std::round(t * (width() - 2 * kp));
			p.drawText(QRect(x - 12, 0, 24, height()), Qt::AlignCenter, s);
		}
	}
}

/* ------------------------------------------------------------------------------------------ */
/* fader                                                                                      */

ConsoleFader::ConsoleFader(obs_fader_t *fader, Qt::Orientation o, bool master_, QWidget *parent)
	: VolumeSlider(fader, o, parent),
	  master(master_)
{
	setMinimum(0);
	setMaximum(int(FADER_PRECISION));
	setToolTip(QTStr("Console.FaderTip"));
	setFocusPolicy(Qt::StrongFocus);
	/* paints its own background (the strip's well gradient), so nothing is left behind */
	setAttribute(Qt::WA_OpaquePaintEvent, true);
	if (o == Qt::Vertical)
		setFixedWidth(master ? 40 : 34);
	else
		setFixedHeight(20);
}

QSize ConsoleFader::sizeHint() const
{
	return orientation() == Qt::Vertical ? QSize(master ? 40 : 34, 160) : QSize(200, 20);
}

QSize ConsoleFader::minimumSizeHint() const
{
	return orientation() == Qt::Vertical ? QSize(master ? 40 : 34, 40) : QSize(160, 20);
}

void ConsoleFader::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	/* background: the strip's well gradient, continued through this widget */
	QWidget *strip = parentWidget();
	while (strip && !strip->inherits("VolControl"))
		strip = strip->parentWidget();
	const bool vert = orientation() == Qt::Vertical;
	if (strip) {
		const QPoint o = mapTo(strip, QPoint(0, 0));
		QLinearGradient well(vert ? QPointF(0, -o.y()) : QPointF(-o.x(), 0),
				     vert ? QPointF(0, strip->height() - o.y()) : QPointF(strip->width() - o.x(), 0));
		well.setColorAt(0, StripTop());
		well.setColorAt(1, StripBottom());
		p.fillRect(rect(), well);
	} else {
		p.fillRect(rect(), StripBottom());
	}
	PaintFader(p, rect(), orientation(), double(value()) / FADER_PRECISION, master, dragging,
		   orientation() == Qt::Vertical ? Zoom() : 1.0);
	if (hasFocus()) {
		p.setRenderHint(QPainter::Antialiasing, false);
		p.setPen(g_modern ? QColor(AccentText().red(), AccentText().green(), AccentText().blue(), g_burgundy ? 110 : 90)
			 : g_desk ? QColor(0xe8, 0x6f, 0x2d, 140)
				  : QColor(0xf8, 0xac, 0x3d, 70));
		p.setBrush(Qt::NoBrush); /* PaintFader leaves the cap gradient as the brush */
		p.drawRect(rect().adjusted(0, 0, -1, -1));
	}
}

int ConsoleFader::PosFromPoint(const QPointF &pt) const
{
	double t;
	const int kp = TrackPad(orientation(), orientation() == Qt::Vertical ? Zoom() : 1.0);
	if (orientation() == Qt::Horizontal)
		t = (pt.x() - kp) / double(std::max(1, width() - 2 * kp));
	else
		t = 1.0 - (pt.y() - kp) / double(std::max(1, height() - 2 * kp));
	t = std::clamp(t, 0.0, 1.0);
	return int(std::round(t * FADER_PRECISION));
}

void ConsoleFader::mousePressEvent(QMouseEvent *e)
{
	if (e->button() != Qt::LeftButton) {
		e->ignore();
		return;
	}
	dragging = true;
	setSliderDown(true);
	setValue(PosFromPoint(e->position()));
	update();
	e->accept();
}

void ConsoleFader::mouseMoveEvent(QMouseEvent *e)
{
	if (!dragging) {
		e->ignore();
		return;
	}
	setValue(PosFromPoint(e->position()));
	e->accept();
}

void ConsoleFader::mouseReleaseEvent(QMouseEvent *e)
{
	if (dragging) {
		dragging = false;
		setSliderDown(false);
		update();
	}
	e->accept();
}

void ConsoleFader::mouseDoubleClickEvent(QMouseEvent *e)
{
	setValue((int)std::round(DbToPos(0.0) * FADER_PRECISION)); /* 0 dB */
	e->accept();
}

void ConsoleFader::wheelEvent(QWheelEvent *e)
{
	const int steps = e->angleDelta().y() / 120;
	if (!steps) {
		e->ignore();
		return;
	}
	setValue(std::clamp(value() + int(steps * 0.02 * FADER_PRECISION), 0, int(FADER_PRECISION)));
	e->accept();
}

/* ------------------------------------------------------------------------------------------ */
/* scribble tape                                                                              */

TapeLabel::TapeLabel(const obs_source_t *source, QWidget *parent) : OBSSourceLabel(source, parent)
{
	setFixedHeight(24);
}

void TapeLabel::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setRenderHint(QPainter::TextAntialiasing);
	const QRectF r = QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5);
	if (Modern()) {
		/* flat band in the track colour */
		const QColor b = band.isValid() ? band : Warm(QColor(0x4a, 0x4c, 0x52));
		p.setPen(Qt::NoPen);
		p.setBrush(b);
		p.drawRoundedRect(r, 3, 3);
		p.setPen(InkOn(b));
	} else if (Desk()) {
		/* black display window with green figures; the track colour as a line along its top */
		p.setPen(QPen(QColor(0x14, 0x14, 0x13), 1));
		p.setBrush(Warm(QColor(0x0e, 0x15, 0x10)));
		p.drawRect(r);
		if (band.isValid())
			p.fillRect(QRectF(r.left() + 1, r.top() + 1, r.width() - 1, 2), band);
		p.setPen(QColor(0x7b, 0xe0, 0x7b));
	} else {
		p.translate(r.center());
		p.rotate(tilt);
		p.translate(-r.center());
		/* tape body */
		p.setPen(QPen(QColor(0, 0, 0, 90), 1));
		p.setBrush(QColor(0xeb, 0xe1, 0xc8));
		p.drawRoundedRect(r, 2, 2);
		QLinearGradient gloss(r.topLeft(), r.bottomLeft());
		gloss.setColorAt(0.0, QColor(255, 255, 255, 90));
		gloss.setColorAt(0.4, QColor(255, 255, 255, 0));
		p.setPen(Qt::NoPen);
		p.setBrush(gloss);
		p.drawRoundedRect(r, 2, 2);
		p.setPen(QColor(0x30, 0x27, 0x1f));
	}
	/* name */
	/* the whole name: shrink the type to fit one line, then two lines, and only cut it
	 * (…) when even the smallest two-line size is too small */
	const qreal z = Zoom();
	const QRectF tr = r.adjusted(3 * z, 0, -3 * z, 0);
	const int halign = alignLeft ? Qt::AlignLeft : Qt::AlignHCenter;
	const QString name = text();
	for (qreal px = 12.5 * z; px >= 8.0 * z - 0.01; px -= 0.5 * z) {
		const QFont f = LabelFont(px, 600);
		if (QFontMetricsF(f).horizontalAdvance(name) <= tr.width()) {
			p.setFont(f);
			p.drawText(tr, halign | Qt::AlignVCenter, name);
			return;
		}
	}
	for (qreal px = 10.0 * z; px >= 7.0 * z - 0.01; px -= 0.5 * z) {
		const QFont f = LabelFont(px, 600);
		const QFontMetricsF fm(f);
		const QRectF need = fm.boundingRect(tr, halign | Qt::AlignVCenter | Qt::TextWrapAnywhere, name);
		if (need.height() <= tr.height() + 1 && fm.lineSpacing() * 2 <= tr.height() + 2) {
			p.setFont(f);
			p.drawText(tr, halign | Qt::AlignVCenter | Qt::TextWrapAnywhere, name);
			return;
		}
	}
	p.setFont(LabelFont(7.0 * z, 600));
	p.drawText(tr, halign | Qt::AlignVCenter,
		   p.fontMetrics().elidedText(name, Qt::ElideRight, int(tr.width())));
}

/* ------------------------------------------------------------------------------------------ */
/* lamp keys                                                                                  */

LampKey::LampKey(Kind k, const QString &text, QWidget *parent) : QPushButton(text, parent), kind(k)
{
	setCheckable(true);
	setAutoDefault(false);
	setFocusPolicy(Qt::TabFocus);
	setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

/* key caption: the monitor key shows a pair of headphones instead of "MON", in the pen colour */
static void KeyLabel(QPainter &p, const QRectF &r, const QString &text, bool headphones)
{
	if (!headphones) {
		p.drawText(r, Qt::AlignCenter, text);
		return;
	}
	const QColor ink = p.pen().color();
	const qreal s = std::max(7.0, std::min(r.width() * 0.62, r.height() * 0.72));
	const QRectF box(r.center().x() - s / 2, r.center().y() - s / 2 + s * 0.02, s, s);
	p.save();
	p.setRenderHint(QPainter::Antialiasing, true);
	/* headband: half a ring over the top */
	const qreal bw = std::max(1.2, s * 0.13);
	p.setPen(QPen(ink, bw, Qt::SolidLine, Qt::RoundCap));
	p.setBrush(Qt::NoBrush);
	const QRectF arc(box.left() + bw / 2 + s * 0.04, box.top() + bw / 2, s - bw - s * 0.08, s * 0.95);
	p.drawArc(arc, 0, 180 * 16);
	/* ear cups */
	p.setPen(Qt::NoPen);
	p.setBrush(ink);
	const qreal cw = s * 0.27, ch = s * 0.44, cy = box.top() + s * 0.47;
	p.drawRoundedRect(QRectF(box.left(), cy, cw, ch), cw * 0.35, cw * 0.35);
	p.drawRoundedRect(QRectF(box.right() - cw, cy, cw, ch), cw * 0.35, cw * 0.35);
	p.restore();
}

void LampKey::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	const bool on = isChecked();
	const bool down = isDown();
	if (g_modern) {
		/* flat key: grey when off, filled with the key's colour when on */
		const QRectF fr = QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5);
		QColor bg, ink;
		if (on) {
			switch (kind) {
			case Mute:
				bg = QColor(0xe5, 0x53, 0x4b);
				ink = Warm(QColor(0xff, 0xff, 0xff));
				break;
			case Solo:
				bg = QColor(0xf2, 0xc9, 0x4c);
				ink = QColor(0x1d, 0x17, 0x05);
				break;
			case Route:
				bg = Accent();
				ink = AccentInk();
				break;
			default: /* monitor (headphones): green, or the burgundy accent in that skin */
				bg = g_burgundy ? QColor(0xc4, 0x50, 0x6d) : QColor(0x47, 0xd1, 0x6c);
				ink = g_burgundy ? QColor(0xff, 0xff, 0xff) : QColor(0x07, 0x1d, 0x0e);
				break;
			}
			if (down)
				bg = bg.darker(115);
		} else {
			bg = down ? Warm(QColor(0x2c, 0x2d, 0x31)) : Warm(QColor(0x3a, 0x3c, 0x41));
			ink = isEnabled() ? Warm(QColor(0xc4, 0xc7, 0xcc)) : Warm(QColor(0x5a, 0x5d, 0x63));
		}
		p.setPen(QPen(Warm(QColor(0x0d, 0x0e, 0x10)), 1));
		p.setBrush(bg);
		p.drawRoundedRect(fr, 3, 3);
		p.setPen(ink);
		p.setFont(LabelFont(10.5 * Zoom(), 700));
		KeyLabel(p, fr, this->text(), kind == Mon);
		if (hasFocus()) {
			p.setPen(QPen(QColor(AccentText().red(), AccentText().green(), AccentText().blue(), g_burgundy ? 170 : 160), 1));
			p.setBrush(Qt::NoBrush);
			p.drawRoundedRect(fr.adjusted(1, 1, -1, -1), 2, 2);
		}
		return;
	}
	if (g_desk) {
		/* square keys: light grey caps, lit in the key's colour */
		QRectF fr = QRectF(rect()).adjusted(1.5, 1.5, -1.5, -2.5);
		if (down)
			fr.translate(0, 1);
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0x14, 0x14, 0x13));
		p.drawRoundedRect(fr.translated(0, 1.5), 1.5, 1.5);
		QColor c0, c1, ink;
		if (on) {
			switch (kind) {
			case Mute:
				c0 = QColor(0xff, 0x6a, 0x58);
				c1 = QColor(0xd4, 0x2e, 0x22);
				ink = Warm(QColor(0xff, 0xff, 0xff));
				break;
			case Solo:
				c0 = QColor(0xff, 0xe0, 0x6e);
				c1 = QColor(0xe8, 0xb0, 0x1c);
				ink = QColor(0x24, 0x1a, 0x02);
				break;
			case Route:
				c0 = QColor(0x7d, 0xb4, 0xff);
				c1 = QColor(0x2f, 0x6f, 0xd0);
				ink = Warm(QColor(0xff, 0xff, 0xff));
				break;
			default:
				c0 = QColor(0x8a, 0xf0, 0x8e);
				c1 = QColor(0x34, 0xb0, 0x4c);
				ink = QColor(0x06, 0x22, 0x0c);
				break;
			}
		} else {
			c0 = QColor(0xf0, 0xf0, 0xec);
			c1 = QColor(0xc8, 0xc9, 0xc5);
			ink = isEnabled() ? Warm(QColor(0x22, 0x24, 0x26)) : Warm(QColor(0x8a, 0x8d, 0x90));
		}
		QLinearGradient g(fr.topLeft(), fr.bottomLeft());
		g.setColorAt(0, c0);
		g.setColorAt(1, c1);
		p.setBrush(g);
		p.setPen(QPen(Warm(QColor(0x3a, 0x3c, 0x3e)), 1));
		p.drawRoundedRect(fr, 1.5, 1.5);
		p.setPen(ink);
		p.setFont(LabelFont(10.5 * Zoom(), 700));
		KeyLabel(p, fr, this->text(), kind == Mon);
		if (hasFocus()) {
			p.setPen(QPen(QColor(0xe8, 0x6f, 0x2d, 200), 1));
			p.setBrush(Qt::NoBrush);
			p.drawRoundedRect(fr.adjusted(1, 1, -1, -1), 1, 1);
		}
		return;
	}
	QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -2.5);
	if (down)
		r.translate(0, 1);
	/* bottom edge */
	p.setPen(Qt::NoPen);
	p.setBrush(Warm(QColor(0x0d, 0x0e, 0x10)));
	p.drawRoundedRect(r.translated(0, 2), 2, 2);
	QColor text;
	if (on) {
		QColor c0, c1;
		switch (kind) {
		case Mute:
			c0 = QColor(0xff, 0x7a, 0x62);
			c1 = QColor(0xa8, 0x2a, 0x1e);
			text = QColor(0xff, 0xf3, 0xee);
			break;
		case Solo:
			c0 = QColor(0xff, 0xd8, 0x8a);
			c1 = QColor(0xc9, 0x8a, 0x2c);
			text = QColor(0x2b, 0x1a, 0x03);
			break;
		case Route:
			c0 = QColor(0x9c, 0xd2, 0xff);
			c1 = QColor(0x2c, 0x6c, 0xae);
			text = QColor(0x06, 0x16, 0x28);
			break;
		default:
			c0 = QColor(0xa6, 0xf2, 0xa8);
			c1 = QColor(0x3e, 0x9e, 0x4a);
			text = Warm(QColor(0x0f, 0x24, 0x14));
			break;
		}
		QRadialGradient g(r.center().x(), r.top() + r.height() * 0.35, r.width() * 0.8);
		g.setColorAt(0, c0);
		g.setColorAt(1, c1);
		p.setBrush(g);
		p.setPen(QPen(QColor(0, 0, 0, 160), 1));
		p.drawRoundedRect(r, 2, 2);
		/* glow halo inside the key edge */
		QColor glow = c0;
		glow.setAlpha(70);
		p.setPen(QPen(glow, 2));
		p.setBrush(Qt::NoBrush);
		p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 2, 2);
	} else {
		QLinearGradient g(r.topLeft(), r.bottomLeft());
		g.setColorAt(0, Warm(QColor(0x3d, 0x41, 0x46)));
		g.setColorAt(1, Warm(QColor(0x27, 0x29, 0x2d)));
		p.setBrush(g);
		p.setPen(QPen(QColor(0, 0, 0), 1));
		p.drawRoundedRect(r, 2, 2);
		p.setPen(QColor(255, 255, 255, 35));
		p.drawLine(QPointF(r.left() + 2, r.top() + 1), QPointF(r.right() - 2, r.top() + 1));
		text = isEnabled() ? Warm(QColor(0x9a, 0xa0, 0xa6)) : Warm(QColor(0x5d, 0x64, 0x69));
	}
	p.setPen(text);
	p.setFont(LabelFont(10.5 * Zoom(), 700));
	KeyLabel(p, r, this->text(), kind == Mon);
	if (hasFocus()) {
		p.setPen(QPen(QColor(0xf8, 0xac, 0x3d, 120), 1));
		p.setBrush(Qt::NoBrush);
		p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 2, 2);
	}
}

/* ------------------------------------------------------------------------------------------ */
/* master strip                                                                               */

MasterStrip::MasterStrip(QWidget *parent) : QWidget(parent)
{
	setObjectName("consoleMaster");
	setAttribute(Qt::WA_OpaquePaintEvent);
	muteKey = new LampKey(LampKey::Mute, "M", this);
	muteKey->setToolTip(QTStr("Mute"));
	connect(muteKey, &QPushButton::toggled, this, [this](bool on) {
		muted = on;
		Apply();
		Save();
		update();
	});

	config_t *cfg = App()->GetUserConfig();
	volDb = config_has_user_value(cfg, "StudioPulse", "MasterVolumeDb")
			? config_get_double(cfg, "StudioPulse", "MasterVolumeDb")
			: 0.0;
	if (volDb < -95.0)
		volDb = -INFINITY;
	muted = config_get_bool(cfg, "StudioPulse", "MasterMuted");
	muteKey->setChecked(muted);
	Apply();

	monKey = new LampKey(LampKey::Mon, "MON", this);
	monKey->setCheckable(true);
	monKey->setVisible(false);
	monKey->setToolTip(QTStr("Console.MonitorMasterKeyTip"));
	connect(monKey, &QPushButton::toggled, this, [this](bool on) { emit MonToggled(on); });

	fxKey = new LampKey(LampKey::Mon, "FX", this);
	fxKey->setCheckable(true);
	fxKey->setVisible(false);
	connect(fxKey, &QPushButton::clicked, this, [this] {
		RefreshFx(); /* the lamp shows the FX state, not the click */
		emit FxClicked();
	});

	setToolTip(QTStr("Console.MasterTip"));
	timer.setInterval(16);
	connect(&timer, &QTimer::timeout, this, &MasterStrip::Tick);
	connect(ConsoleBus::Get(), &ConsoleBus::ZoomChanged, this, &MasterStrip::ApplyZoom);
	SetOrientation(Qt::Vertical);
}

void MasterStrip::ApplyZoom()
{
	z = orient == Qt::Vertical ? Zoom() : 1.0;
	if (orient == Qt::Vertical) {
		setFixedWidth(Zi(112));
		/* constant minimum (the 2/3 size): the height decides the zoom, not the other way round */
		setMinimumHeight((int)std::ceil(kMinStripHeight * kMinZoom));
		/* MUTE and MON share the row (MUTE alone without the DAW MASTER bus) */
		const bool mon = (bool)busProvider;
		muteKey->setFixedSize(Zi(mon ? 44 : 92), Zi(24));
		monKey->setFixedSize(Zi(44), Zi(24));
		fxKey->setFixedSize(Zi(92), Zi(22));
	}
	DoLayout();
	update();
}

QRect MasterStrip::ToDevice(const QRect &r) const
{
	if (z == 1.0)
		return r;
	return QRect((int)std::floor(r.left() * z) - 1, (int)std::floor(r.top() * z) - 1,
		     (int)std::ceil(r.width() * z) + 3, (int)std::ceil(r.height() * z) + 3);
}

void MasterStrip::SetOrientation(Qt::Orientation o)
{
	orient = o;
	if (o == Qt::Vertical) {
		setMaximumHeight(QWIDGETSIZE_MAX);
		ApplyZoom();
		return;
	} else {
		z = 1.0;
		setFixedHeight(54);
		setMinimumWidth(0);
		setMaximumWidth(QWIDGETSIZE_MAX);
		muteKey->setFixedSize(58, 22);
		monKey->setFixedSize(58, 22);
		fxKey->setFixedSize(58, 22);
	}
	DoLayout();
	update();
}

void MasterStrip::SetPfl(bool) {}

MasterStrip::~MasterStrip()
{
	if (busMeter) {
		obs_volmeter_remove_callback(busMeter, BusMeterCallback, this);
		obs_volmeter_destroy(busMeter);
	}
}

void MasterStrip::SetBusProvider(std::function<OBSSource()> provider)
{
	busProvider = std::move(provider);
	/* the overall gain is no longer the strip's: keep it neutral (an earlier setting would
	 * otherwise stay applied to everything, out of reach) */
	obs_set_master_volume(1.0f);
	if (!busMeter) {
		busMeter = obs_volmeter_create(OBS_FADER_LOG);
		obs_volmeter_add_callback(busMeter, BusMeterCallback, this);
	}
	setToolTip(QTStr("Console.MasterBusTip"));
	monKey->setVisible(true);
	AttachBus();
	if (orient == Qt::Vertical)
		ApplyZoom(); /* MUTE makes room for MON */
	else
		DoLayout();
}

void MasterStrip::SetMon(bool on)
{
	QSignalBlocker b(monKey);
	monKey->setChecked(on);
}

void MasterStrip::BusMeterCallback(void *param, const float[MAX_AUDIO_CHANNELS], const float peak[MAX_AUDIO_CHANNELS],
				   const float[MAX_AUDIO_CHANNELS])
{
	auto *m = static_cast<MasterStrip *>(param);
	const size_t ch = audio_output_get_channels(obs_get_audio());
	for (int c = 0; c < 2; c++) {
		const float db = peak[(ch < 2) ? 0 : c];
		const float lin = std::isfinite(db) && db > -200.0f ? std::pow(10.0f, db / 20.0f) : 0.0f;
		const float cur = m->busPeak[c].load();
		if (lin > cur)
			m->busPeak[c].store(lin);
	}
}

/* the MASTER source (DAW): attach the meter to the current one (it changes with the scene
 * collection) */
void MasterStrip::AttachBus()
{
	if (!busProvider)
		return;
	OBSSource src = busProvider();
	OBSSourceAutoRelease cur = OBSGetStrongRef(busWeak);
	if (src.Get() == cur.Get())
		return;
	obs_volmeter_detach_source(busMeter);
	busWeak = OBSGetWeakRef(src);
	if (src)
		obs_volmeter_attach_source(busMeter, src);
	SyncFromBus();
}

/* fader and MUTE follow the source (also changed from Advanced Audio Properties) */
void MasterStrip::SyncFromBus()
{
	OBSSourceAutoRelease src = OBSGetStrongRef(busWeak);
	if (!src || dragging)
		return;
	const float mul = obs_source_get_volume(src);
	const double db = mul > 0.0f ? 20.0 * std::log10(mul) : -INFINITY;
	const bool m = obs_source_muted(src);
	if (std::abs(db - volDb) > 0.01 || (std::isinf(db) != std::isinf(volDb)) || m != muted) {
		volDb = db < -95.0 ? -INFINITY : db;
		muted = m;
		QSignalBlocker b(muteKey);
		muteKey->setChecked(muted);
		update();
	}
}

void MasterStrip::SetFxProvider(std::function<FxState()> provider)
{
	fxProvider = std::move(provider);
	fxKey->setVisible((bool)fxProvider);
	RefreshFx();
	DoLayout();
	update();
}

void MasterStrip::RefreshFx()
{
	if (!fxProvider)
		return;
	const FxState st = fxProvider();
	fxKey->setChecked(st.on > 0);
	fxKey->setText(st.count ? QString("FX %1").arg(st.count) : QString("+ FX"));
	QString tip = QTStr("Console.MasterFxTip");
	if (!st.names.isEmpty())
		tip += "\n\n" + st.names;
	fxKey->setToolTip(tip);
}

void MasterStrip::Apply()
{
	if (busProvider) {
		OBSSourceAutoRelease src = OBSGetStrongRef(busWeak);
		if (src) {
			obs_source_set_volume(src, std::isinf(volDb) ? 0.0f : (float)std::pow(10.0, volDb / 20.0));
			obs_source_set_muted(src, muted);
		}
		return;
	}
	const double gain = muted || std::isinf(volDb) ? 0.0 : std::pow(10.0, volDb / 20.0);
	obs_set_master_volume((float)gain);
}

void MasterStrip::Save()
{
	if (busProvider) { /* volume and mute are the MASTER source's: saved with the scene collection */
		if (OBSBasic *main = OBSBasic::Get())
			main->SaveProject();
		return;
	}
	config_t *cfg = App()->GetUserConfig();
	config_set_double(cfg, "StudioPulse", "MasterVolumeDb", std::isinf(volDb) ? -100.0 : volDb);
	config_set_bool(cfg, "StudioPulse", "MasterMuted", muted);
}

static constexpr double kMeterDecayFast = 23.53; /* dB/s, OBS "Fast" meter decay */

/* the 60 Hz meter timer runs only while the strip is shown (mixer dock closed or another
 * layout: nothing to animate) */
void MasterStrip::showEvent(QShowEvent *e)
{
	QWidget::showEvent(e);
	lastTick = 0;
	/* the peaks collected while hidden are old news: start from the current audio */
	float drop[2];
	if (busProvider) {
		for (int c = 0; c < 2; c++)
			busPeak[c].exchange(-1.0f);
	} else {
		obs_get_master_peak(drop);
	}
	for (int c = 0; c < 2; c++) {
		level[c] = peak[c] = -120.0f;
		peakTime[c] = 0;
	}
	fxPoll = busPoll = 29; /* catch up at once on what changed while hidden */
	decayPoll = 0;
	timer.start();
}

void MasterStrip::hideEvent(QHideEvent *e)
{
	QWidget::hideEvent(e);
	timer.stop();
}

void MasterStrip::Tick()
{
	if (fxProvider && ++fxPoll >= 30) { /* ~0.5 s: FX added, removed or switched elsewhere */
		fxPoll = 0;
		RefreshFx();
	}
	float pk[2];
	if (busProvider) {
		if (++busPoll >= 30) { /* ~0.5 s */
			busPoll = 0;
			AttachBus();
			SyncFromBus();
		}
		for (int c = 0; c < 2; c++)
			pk[c] = busPeak[c].exchange(-1.0f);
	} else {
		obs_get_master_peak(pk);
	}
	const qint64 now = QDateTime::currentMSecsSinceEpoch();
	const double dt = lastTick ? std::clamp((now - lastTick) / 1000.0, 0.0, 0.25) : 0.0;
	lastTick = now;
	/* same ballistics as the channel meters: rise at once, fall at the decay rate set in
	 * Settings > Audio (Fast by default) */
	if (decayPoll-- <= 0) { /* not every frame: a config read takes a lock and parses */
		decayPoll = 30;
		OBSBasic *main = OBSBasic::Get();
		decayRate = main && main->Config() ? config_get_double(main->Config(), "Audio", "MeterDecayRate")
						   : kMeterDecayFast;
	}
	const double rate = decayRate;
	const float decay = float((rate > 0.0 ? rate : kMeterDecayFast) * dt);
	for (int c = 0; c < 2; c++) {
		if (!std::isfinite(level[c]))
			level[c] = -120.0f;
		if (!std::isfinite(peak[c]) || peak[c] < -120.0f)
			peak[c] = -120.0f;
		/* no new audio since the last redraw (negative): only the fall continues */
		const bool fresh = !(pk[c] < 0.0f);
		/* a filter emitting inf/NaN must not freeze the meter (NaN would stick for good) */
		float db = std::isfinite(pk[c]) && pk[c] > 0.0f ? 20.0f * std::log10(pk[c]) : -120.0f;
		db = std::clamp(db, -120.0f, 6.0f);
		if (fresh && db >= level[c])
			level[c] = db;
		else
			level[c] = std::max(level[c] - decay, fresh ? db : -120.0f);
		if (fresh && db >= peak[c]) {
			peak[c] = db;
			peakTime[c] = now;
		} else if (now - peakTime[c] > 1400) {
			peak[c] = std::max(peak[c] - decay, level[c]);
		}
	}
	/* repaint only when the meter would look different (a silent MASTER stays still) */
	bool changed = false;
	for (int c = 0; c < 2; c++)
		if (level[c] != shownLevel[c] || peak[c] != shownPeak[c]) /* silence is exactly -120 */
			changed = true;
	if (!changed)
		return;
	for (int c = 0; c < 2; c++) {
		shownLevel[c] = level[c];
		shownPeak[c] = peak[c];
	}
	update(ToDevice(meterRect[0].united(meterRect[1])));
}

void MasterStrip::DoLayout()
{
	const int kp = TrackPad(orient);
	/* vertical: laid out at full size and painted scaled by z */
	const int W = (int)std::lround(width() / z), H = (int)std::lround(height() / z);
	auto placeKey = [this](int x, int y) { muteKey->move((int)std::lround(x * z), (int)std::lround(y * z)); };
	auto placeFx = [this](int x, int y) { fxKey->move((int)std::lround(x * z), (int)std::lround(y * z)); };
	auto placeMon = [this](int x, int y) { monKey->move((int)std::lround(x * z), (int)std::lround(y * z)); };
	const bool fx = (bool)fxProvider;
	const bool mon = (bool)busProvider;
	if (orient == Qt::Vertical) {
		tapeRect = QRect((W - 92) / 2, 8, 92, 24);
		/* MASTER bus FX key under the tape (DAW build) */
		fxRect = fx ? QRect((W - 92) / 2, tapeRect.bottom() + 6, 92, 22) : QRect();
		if (fx)
			placeFx(fxRect.left(), fxRect.top());
		/* same top as the channel strips: tape, 7 px gap, 4 px zone margin (no "L · R" line,
		 * as the strips have no source type line) */
		const int zoneTop = (fx ? fxRect.bottom() + 1 : tapeRect.top() + tapeRect.height()) + 7 + 4;
		const int zoneBottom = H - 8 - 26 - 7 - 20 - 7 - 4; /* (no "MST" label) */
		const int zw = 20 + 2 + 12 + 2 + 12 + 2 + 40;
		int x = (W - zw) / 2;
		scaleRect = QRect(x, zoneTop, 20, zoneBottom - zoneTop);
		x += 22;
		meterRect[0] = QRect(x, zoneTop + kp, 12, zoneBottom - zoneTop - 2 * kp);
		x += 14;
		meterRect[1] = QRect(x, zoneTop + kp, 12, zoneBottom - zoneTop - 2 * kp);
		x += 14;
		faderRect = QRect(x, zoneTop, 40, zoneBottom - zoneTop);
		readoutRect = QRect((W - 92) / 2, zoneBottom + 4 + 7, 92, 20);
		placeKey((W - 92) / 2, readoutRect.bottom() + 8);
		if (mon)
			placeMon((W - 92) / 2 + 48, readoutRect.bottom() + 8);
		numberRect = QRect(0, H - 8 - 12, W, 12);
	} else {
		/* number · tape · [L R meters / fader / scale] · readout · MUTE */
		const int cy = H / 2;
		numberRect = QRect();
		tapeRect = QRect(10, cy - 11, 118, 22);
		const int x0 = tapeRect.right() + 10;
		const int x1 = W - 10 - 58 - 10 - 58 - 10 - (fx ? 58 + 10 : 0) - (mon ? 58 + 10 : 0);
		meterRect[0] = QRect(x0 + kp, 7, std::max(10, x1 - x0 - 2 * kp), 7);
		meterRect[1] = QRect(x0 + kp, 15, std::max(10, x1 - x0 - 2 * kp), 7);
		faderRect = QRect(x0, 22, std::max(20, x1 - x0), 20);
		scaleRect = QRect(x0, 42, std::max(20, x1 - x0), 11);
		readoutRect = QRect(x1 + 10, cy - 10, 58, 20);
		placeKey(readoutRect.right() + 11, cy - 11);
		const int monW = mon ? 58 + 10 : 0;
		if (mon)
			placeMon(readoutRect.right() + 11 + 58 + 10, cy - 11);
		fxRect = fx ? QRect(readoutRect.right() + 11 + 58 + 10 + monW, cy - 11, 58, 22) : QRect();
		if (fx)
			placeFx(fxRect.left(), fxRect.top());
	}
}

void MasterStrip::resizeEvent(QResizeEvent *)
{
	DoLayout();
}

void MasterStrip::paintEvent(QPaintEvent *)
{
	const int kp = TrackPad(orient);
	QPainter p(this);
	/* panel */
	QLinearGradient bg(0, 0, orient == Qt::Vertical ? 0 : width(), orient == Qt::Vertical ? height() : 0);
	const bool modern = Modern();
	const bool desk = Desk();
	bg.setColorAt(0, modern ? Warm(QColor(0x2e, 0x2f, 0x33)) : desk ? QColor(0x5b, 0x5b, 0x58) : Warm(QColor(0x2e, 0x3a, 0x42)));
	bg.setColorAt(1, modern ? Warm(QColor(0x28, 0x29, 0x2d)) : desk ? QColor(0x48, 0x48, 0x46) : Warm(QColor(0x25, 0x30, 0x37)));
	p.fillRect(rect(), bg);
	p.fillRect(orient == Qt::Vertical ? QRect(0, 0, 2, height()) : QRect(0, 0, width(), 2),
		   modern ? Warm(QColor(0x0d, 0x0e, 0x10)) : Warm(QColor(0x07, 0x08, 0x0a)));
	p.scale(z, z);

	/* tape (modern: a neutral band) */
	p.save();
	p.setRenderHint(QPainter::Antialiasing);
	if (modern) {
		p.setPen(Qt::NoPen);
		p.setBrush(Warm(QColor(0x5b, 0x5e, 0x66)));
		p.drawRoundedRect(QRectF(tapeRect).adjusted(0.5, 0.5, -0.5, -0.5), 3, 3);
		p.setPen(Warm(QColor(0xf4, 0xf5, 0xf7)));
	} else if (desk) {
		p.setPen(QPen(QColor(0x14, 0x14, 0x13), 1));
		p.setBrush(Warm(QColor(0x0e, 0x15, 0x10)));
		p.drawRect(QRectF(tapeRect).adjusted(0.5, 0.5, -0.5, -0.5));
		p.fillRect(QRectF(tapeRect).adjusted(1, 1, -1, 0).adjusted(0, 0, 0, 2 - tapeRect.height()),
			   QColor(0xf0, 0x82, 0x2e));
		p.setPen(QColor(0x7b, 0xe0, 0x7b));
	} else {
		p.setPen(QPen(QColor(0, 0, 0, 90), 1));
		p.setBrush(QColor(0xef, 0xca, 0x9f));
		p.drawRoundedRect(QRectF(tapeRect).adjusted(0.5, 0.5, -0.5, -0.5), 2, 2);
		p.setPen(QColor(0x30, 0x27, 0x1f));
	}
	p.setFont(LabelFont(12.5, 700));
	p.drawText(tapeRect.adjusted(6, 0, -6, 0),
		   orient == Qt::Vertical ? Qt::AlignCenter : Qt::AlignLeft | Qt::AlignVCenter,
		   Engrave("Console.Master"));
	p.restore();

	if (orient == Qt::Vertical) {
		/* scale */
		p.setFont(LabelFont(10, 600));
		p.setPen(modern ? Warm(QColor(0x80, 0x84, 0x8c)) : desk ? QColor(0x6c, 0xcf, 0x6c) : QColor(0xa9, 0xa4, 0x9b));
		for (double d : {kMaxDb, 0.0, -5.0, -10.0, -20.0, -30.0, -40.0, (double)-INFINITY}) {
			const int y = scaleRect.top() + kp +
				      (int)std::round((1.0 - DbToPos(d)) * (scaleRect.height() - 2 * kp));
			p.drawText(QRect(scaleRect.left(), y - 7, scaleRect.width() - 2, 14),
				   Qt::AlignRight | Qt::AlignVCenter, ScaleText(d));
		}
	} else {
		p.setFont(LabelFont(9.5, 600));
		p.setPen(modern ? Warm(QColor(0x80, 0x84, 0x8c)) : desk ? QColor(0x6c, 0xcf, 0x6c) : QColor(0xa9, 0xa4, 0x9b));
		for (double d : {kMaxDb, 0.0, -5.0, -10.0, -20.0, -30.0, -40.0, (double)-INFINITY}) {
			const int x =
				scaleRect.left() + kp + (int)std::round(DbToPos(d) * (scaleRect.width() - 2 * kp));
			p.drawText(QRect(x - 12, scaleRect.top(), 24, scaleRect.height()), Qt::AlignCenter,
				   ScaleText(d));
		}
	}

	/* meters */
	for (int c = 0; c < 2; c++)
		PaintLedMeter(p, meterRect[c], 1, &level[c], &peak[c], orient, busProvider && muted);

	/* fader */
	PaintFader(p, faderRect, orient, DbToPos(volDb), true, dragging);
	p.setRenderHint(QPainter::Antialiasing, false);

	/* readout */
	p.fillRect(readoutRect, modern ? Warm(QColor(0x14, 0x15, 0x18)) : desk ? Warm(QColor(0x0e, 0x15, 0x10)) : QColor(0x0b, 0x07, 0x05));
	p.setPen(modern ? Warm(QColor(0x0d, 0x0e, 0x10)) : QColor(0, 0, 0));
	p.drawRect(readoutRect.adjusted(0, 0, -1, -1));
	if (muted) {
		p.setPen(modern ? QColor(0xff, 0x52, 0x52) : QColor(0xf1, 0x45, 0x3b));
		p.setFont(MonoFont(11.5, 500));
		p.drawText(readoutRect, Qt::AlignCenter, "MUTE");
	} else {
		p.setPen(modern ? Warm(QColor(0xe4, 0xe5, 0xe8)) : desk ? QColor(0x7b, 0xe0, 0x7b) : QColor(0xf8, 0xac, 0x3d));
		p.setFont(MonoFont(11.5, 500));
		p.drawText(readoutRect, Qt::AlignCenter, FormatDb(volDb) + (orient == Qt::Vertical ? " dB" : ""));
	}


}

void MasterStrip::SetFromPoint(const QPointF &pt)
{
	const int kp = TrackPad(orient);
	double t;
	if (orient == Qt::Horizontal)
		t = (pt.x() - faderRect.left() - kp) / double(std::max(1, faderRect.width() - 2 * kp));
	else
		t = 1.0 - (pt.y() - faderRect.top() - kp) / double(std::max(1, faderRect.height() - 2 * kp));
	volDb = PosToDb(std::clamp(t, 0.0, 1.0));
	Apply();
	update();
}

void MasterStrip::mousePressEvent(QMouseEvent *e)
{
	if (e->button() == Qt::LeftButton && faderRect.adjusted(-4, 0, 4, 0).contains((e->position() / z).toPoint())) {
		dragging = true;
		SetFromPoint(e->position() / z);
	}
}

void MasterStrip::mouseMoveEvent(QMouseEvent *e)
{
	if (dragging)
		SetFromPoint(e->position() / z);
}

void MasterStrip::mouseReleaseEvent(QMouseEvent *)
{
	if (dragging) {
		dragging = false;
		Save();
		update();
	}
}

void MasterStrip::mouseDoubleClickEvent(QMouseEvent *e)
{
	if (faderRect.adjusted(-4, 0, 4, 0).contains((e->position() / z).toPoint())) {
		volDb = 0.0;
		Apply();
		Save();
		update();
	}
}

void MasterStrip::wheelEvent(QWheelEvent *e)
{
	const int steps = e->angleDelta().y() / 120;
	if (!steps)
		return;
	volDb = PosToDb(std::clamp(DbToPos(volDb) + steps * 0.02, 0.0, 1.0));
	Apply();
	Save();
	update();
}

/* ------------------------------------------------------------------------------------------ */
/* monitor header                                                                             */


MonitorHeader::MonitorHeader(QWidget *parent) : QWidget(parent)
{
	setFixedHeight(22);
	setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
	poll.setInterval(400);
	connect(&poll, &QTimer::timeout, this, [this] {
		OBSBasic *main = OBSBasic::Get();
		const bool on = kind == Preview ? true : (main && main->StreamingActive());
		if (on != lit) {
			lit = on;
			update();
		}
	});
	poll.start();
}

void MonitorHeader::Set(Kind k, const QString &name)
{
	if (k == kind && name == scene)
		return;
	kind = k;
	scene = name;
	lit = kind == Preview ? true : lit;
	update();
}

void MonitorHeader::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	p.setRenderHint(QPainter::TextAntialiasing);
	const QString tag = Engrave(kind == Preview ? "Console.Preview" : "Console.Program");
	QFont tf = LabelFont(13, 700);
	tf.setLetterSpacing(QFont::PercentageSpacing, 125);
	p.setFont(tf);
	const bool modern = Modern();
	/* light engraving on the desk's metal */
	p.setPen(modern ? Warm(QColor(0xa3, 0xa6, 0xad)) : Desk() ? QColor(0xd2, 0xd1, 0xcb) : QColor(0xa9, 0xa4, 0x9b));
	const int tw = QFontMetrics(tf).horizontalAdvance(tag);
	p.drawText(QRect(4, 0, tw + 4, height()), Qt::AlignLeft | Qt::AlignVCenter, tag);
	p.setFont(MonoFont(11.5));
	p.setPen(modern ? Warm(QColor(0x6e, 0x72, 0x7a)) : Desk() ? QColor(0x8d, 0x8c, 0x86) : Warm(QColor(0x6b, 0x73, 0x78)));

	/* tally lamp at the right */
	const QString lamp = Engrave(kind == Preview ? "Console.Pvw" : "Console.OnAir");
	QFont lf = LabelFont(12.5, 700);
	lf.setLetterSpacing(QFont::PercentageSpacing, 125);
	const int lw = QFontMetrics(lf).horizontalAdvance(lamp) + 20;
	const QRectF lr(width() - lw - 4, 2, lw, height() - 4);
	const QRect sr(tw + 16, 0, std::max(0, int(lr.left()) - tw - 24), height());
	p.drawText(sr, Qt::AlignLeft | Qt::AlignVCenter,
		   QFontMetrics(p.font()).elidedText(scene, Qt::ElideRight, sr.width()));
	if (modern) {
		/* flat pill: red ON AIR / green PVW while lit, dark when not */
		const QColor on = kind == Preview ? QColor(0x47, 0xd1, 0x6c) : QColor(0xe5, 0x53, 0x4b);
		p.setPen(Qt::NoPen);
		p.setBrush(lit ? on : Warm(QColor(0x2a, 0x2b, 0x2f)));
		p.drawRoundedRect(lr, 4, 4);
		p.setPen(lit ? (kind == Preview ? Warm(QColor(0x07, 0x1d, 0x0e)) : Warm(QColor(0xff, 0xff, 0xff)))
			     : Warm(QColor(0x5a, 0x5d, 0x63)));
	} else if (lit) {
		const QColor c0 = kind == Preview ? QColor(0x8d, 0xe0, 0x8f) : QColor(0xff, 0x6a, 0x55);
		const QColor c1 = kind == Preview ? QColor(0x2f, 0x7a, 0x3a) : QColor(0x9e, 0x24, 0x1a);
		QColor glow = c0;
		glow.setAlpha(60);
		p.setPen(Qt::NoPen);
		p.setBrush(glow);
		p.drawRoundedRect(lr.adjusted(-2, -2, 2, 2), 3, 3);
		QRadialGradient g(lr.center(), lr.width() * 0.7);
		g.setColorAt(0, c0);
		g.setColorAt(1, c1);
		p.setBrush(g);
		p.drawRoundedRect(lr, 2, 2);
		p.setPen(kind == Preview ? Warm(QColor(0x0f, 0x24, 0x14)) : QColor(0xff, 0xf4, 0xef));
	} else {
		p.setPen(Qt::NoPen);
		p.setBrush(QColor(0x1d, 0x14, 0x12));
		p.drawRoundedRect(lr, 2, 2);
		p.setPen(QColor(0x4b, 0x2a, 0x26));
	}
	p.setFont(lf);
	p.drawText(lr, Qt::AlignCenter, lamp);
}

/* ------------------------------------------------------------------------------------------ */
/* LANG switch                                                                                */

#include <utility/platform.hpp>

LangSwitch::LangSwitch(QWidget *parent) : QWidget(parent)
{
	setFixedSize(3 * 38, 22);
	setCursor(Qt::PointingHandCursor);
	const QString m = LangMode();
	index = m == "ko" ? 0 : m == "en" ? 1 : 2;
	setToolTip(QTStr("Console.LangTip"));
}

void LangSwitch::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.setRenderHint(QPainter::Antialiasing);
	const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -1.5);
	const char *labels[] = {"\xed\x95\x9c", "EN", "MIX"}; /* 한 */
	if (Modern()) {
		/* segmented control: dark track, the picked segment in the accent colour */
		p.setPen(QPen(Warm(QColor(0x0d, 0x0e, 0x10)), 1));
		p.setBrush(Warm(QColor(0x2a, 0x2b, 0x2f)));
		p.drawRoundedRect(r, 4, 4);
		const QRectF th(r.left() + 1.5 + index * 38, r.top() + 1.5, 35, r.height() - 3);
		p.setPen(Qt::NoPen);
		p.setBrush(Accent());
		p.drawRoundedRect(th, 3, 3);
		p.setFont(LabelFont(12, 700));
		for (int i = 0; i < 3; i++) {
			p.setPen(i == index ? AccentInk() : Warm(QColor(0xa3, 0xa6, 0xad)));
			p.drawText(QRectF(r.left() + 1 + i * 38, r.top(), 36, r.height()), Qt::AlignCenter,
				   QString::fromUtf8(labels[i]));
		}
		return;
	}
	/* track */
	QLinearGradient tg(r.topLeft(), r.bottomLeft());
	tg.setColorAt(0, Warm(QColor(0x1a, 0x1d, 0x21)));
	tg.setColorAt(1, Warm(QColor(0x2b, 0x30, 0x36)));
	p.setPen(QPen(QColor(0, 0, 0), 1));
	p.setBrush(tg);
	p.drawRoundedRect(r, 3, 3);
	p.setPen(QColor(255, 255, 255, 120));
	p.drawLine(QPointF(r.left() + 2, r.bottom() + 1), QPointF(r.right() - 2, r.bottom() + 1));
	/* thumb: ivory metal with ribs */
	const QRectF th(r.left() + 1 + index * 38, r.top() + 1.5, 36, r.height() - 3);
	QLinearGradient g(th.topLeft(), th.bottomLeft());
	g.setColorAt(0, QColor(0xf2, 0xef, 0xe6));
	g.setColorAt(1, QColor(0xbd, 0xb8, 0xab));
	p.setPen(QPen(QColor(0, 0, 0, 150), 1));
	p.setBrush(g);
	p.drawRoundedRect(th, 2, 2);
	p.setRenderHint(QPainter::Antialiasing, false);
	p.setPen(QColor(0, 0, 0, 30));
	for (int x = int(th.left()) + 3; x < th.right() - 2; x += 3)
		p.drawLine(x, int(th.top()) + 2, x, int(th.bottom()) - 2);
	/* labels */
	p.setFont(LabelFont(12, 700));
	for (int i = 0; i < 3; i++) {
		p.setPen(i == index ? Warm(QColor(0x12, 0x14, 0x17)) : Warm(QColor(0x8c, 0x93, 0x9b)));
		p.drawText(QRectF(r.left() + 1 + i * 38, r.top(), 36, r.height()), Qt::AlignCenter,
			   QString::fromUtf8(labels[i]));
	}
}

void LangSwitch::mousePressEvent(QMouseEvent *e)
{
	const int i = std::clamp(int(e->position().x() / 38), 0, 2);
	if (i == index)
		return;
	index = i;
	update();
	emit Picked(i);
}

/* ------------------------------------------------------------------------------------------ */
/* wood cheeks                                                                                */

WoodCheek::WoodCheek(bool right_, QWidget *parent) : QWidget(parent), right(right_)
{
	setAttribute(Qt::WA_TransparentForMouseEvents);
	std::string path;
	if (GetDataFilePath(right ? "themes/Vintage/wood-right.png" : "themes/Vintage/wood.png", path))
		wood.load(QString::fromStdString(path));
}

void WoodCheek::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	if (!wood.isNull())
		p.drawTiledPixmap(rect(), wood);
	else
		p.fillRect(rect(), QColor(0x4a, 0x29, 0x15));
	/* inner bevel facing the console */
	QLinearGradient g(right ? QPointF(0, 0) : QPointF(width(), 0), right ? QPointF(4, 0) : QPointF(width() - 4, 0));
	g.setColorAt(0, QColor(0, 0, 0, 130));
	g.setColorAt(1, QColor(0, 0, 0, 0));
	p.fillRect(rect(), g);
}

CheekFrame::CheekFrame(QWidget *w) : QObject(w), window(w)
{
	left = new WoodCheek(false, w);
	right = new WoodCheek(true, w);
	w->installEventFilter(this);
	connect(ConsoleBus::Get(), &ConsoleBus::SkinChanged, this, &CheekFrame::ApplySkin);
	ApplySkin();
}

void CheekFrame::ApplySkin()
{
	const bool on = Vintage();
	window->setContentsMargins(on ? 22 : 0, 0, on ? 22 : 0, 0);
	left->setVisible(on);
	right->setVisible(on);
	if (on)
		Place();
}

void CheekFrame::Place()
{
	left->setGeometry(0, 0, 22, window->height());
	right->setGeometry(window->width() - 22, 0, 22, window->height());
	left->raise();
	right->raise();
}

bool CheekFrame::eventFilter(QObject *obj, QEvent *event)
{
	if (obj == window && (event->type() == QEvent::Resize || event->type() == QEvent::Show))
		Place();
	return false;
}
