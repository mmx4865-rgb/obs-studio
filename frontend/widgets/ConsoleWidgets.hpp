/******************************************************************************
    StudioPulse "vintage console" mixer parts: fader law, LED meter painter,
    dB scale, fader, scribble tape, lamp keys and the master strip.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <functional>
#include <atomic>

#include <obs.hpp>

#include <components/OBSSourceLabel.hpp>
#include <components/VolumeSlider.hpp>

#include <QPushButton>
#include <QTimer>
#include <QWidget>

#include <cmath>

class QLabel;

namespace Console {

/* Fader law shared by fader position, meter and scale (0 = bottom, 1 = top = +12 dB, as on a
 * DAW fader). +12, +6, 0, -5, -10, -20, -30, -40, -60 dB -> 1, .92, .84, .73, .62, .44, .30, .18,
 * .05; -60..-90 fades to 0. */
constexpr double kMaxDb = 12.0;
double DbToPos(double db);
double PosToDb(double pos);   /* -INFINITY at the bottom */
QString FormatDb(double db);  /* "+3.0", "-3.0", "0.0", "-∞" */
QString ScaleText(double db); /* scale mark: "+12", "0", "5" (= -5), "∞" */

/* Track inset: positions run from TrackPad() to length - TrackPad(), so the fader cap (42 px
 * tall standing, 18 px wide lying down, at full size) stays whole at 0 dB and at -inf.
 * Fader, scale and meter all use it, so levels line up with the marks. */
inline int TrackPad(Qt::Orientation o, double zoom = 1.0)
{
	return o == Qt::Horizontal ? 10 : (int)(21.0 * zoom + 0.5) + 2;
}

/* Stereo LED bar: 3 px segment pitch (2 lit + 1 gap); levels / peaks in dBFS. dim (muted):
 * the level still moves, in greys. */
void PaintLedMeter(QPainter &p, const QRect &r, int channels, const float *levelDb, const float *peakDb,
		   Qt::Orientation o, bool dim);

QFont LabelFont(qreal px, int weight = 700); /* Barlow Condensed */

/* Skin of the console parts, from the theme (OBSApp::SetTheme): the vintage console (also used
 * with OBS' own themes) or the flat "modern DAW" look of the theme com.studiopulse.Modern.
 * Vintage() is true only with the vintage theme itself (walnut cheeks). Changing it emits
 * ConsoleBus::SkinChanged. */
bool Modern();
bool Vintage();
/* "studio desk" look of the theme com.studiopulse.Desk: light grey channel strips, black fader
 * caps, square lit keys and LED meters, like a large-format analog desk (an original design) */
bool Desk();
/* "burgundy DAW" look of the theme com.studiopulse.Burgundy: the flat modern painting on warm
 * charcoal strips with a burgundy red accent (Modern() is true with it too) */
bool Burgundy();
void SetSkin(bool vintage, bool modern, bool desk, bool burgundy = false);
/* the flat skins' accent: blue (modern) or burgundy red, and the text drawn on it */
QColor Accent();
QColor AccentInk();
/* the accent for text and thin lines on a dark panel (lighter where the accent itself is dark) */
QColor AccentText();
/* the modern skin's cool greys, turned to warm (reddish) charcoal for the burgundy skin */
QColor Warm(const QColor &c);
QString WarmSheet(const QString &sheet);
/* skin name for the console title: "VINTAGE CONSOLE", "MODERN DAW", "STUDIO DESK", "BURGUNDY DAW" */
QString SkinTitle();
/* dark text on the light desk strips, grey on the dark ones */
QColor StripInk();
/* channel strip background (top and bottom of its gradient) */
QColor StripTop();
QColor StripBottom();
/* text colour readable on a track colour band */
QColor InkOn(const QColor &band);

/* LANG switch: "ko" (all Korean), "en" (all English), "mix" (console engravings in English,
 * menus and lists in Korean; the default) */
QString LangMode();
/* console engraving (MUTE, SOLO, ON AIR, ...): Korean in "ko" mode, English otherwise */
QString Engrave(const char *key);
QFont MonoFont(qreal px, int weight = 400); /* IBM Plex Mono */

/* Mixer zoom: the vertical console scales as a whole (sizes, fonts, keys, master) when the mixer
 * is lower than its full height, down to 2/3, so it keeps its look instead of squeezing parts. */
constexpr int kFullMixerHeight = 380; /* with the FX slots and the track number */
/* vertical channel strip width: scale 20 + 2 + meter 12 + 2 + fader 34 = 70, plus 4 px each side */
constexpr int kStripWidth = 78;
constexpr double kMinZoom = 2.0 / 3.0;
double Zoom();
inline int Zi(double v)
{
	return (int)std::lround(v * Zoom());
}
/* recompute from the mixer body's height (vertical) or reset to 1 (rows) */
void UpdateZoom(QWidget *mixerBody, bool vertical);

} // namespace Console

/* console-wide notifications (solo / PFL lamp) */
class ConsoleBus : public QObject {
	Q_OBJECT
public:
	static ConsoleBus *Get();
	/* release every solo (the SOLO lamp above the mixer) */
	static void ClearAllSolos();

protected:
	bool eventFilter(QObject *obj, QEvent *event) override;

signals:
	void SoloChanged();
	void ZoomChanged();
	/* headphones = MASTER switched (Track::SetMonitorMasterMode) */
	void MonitorMasterChanged(bool on);
	/* theme switched between the vintage, modern and desk console looks */
	void SkinChanged();
};

/* dB labels 0 5 10 20 30 40 ∞ placed with the fader law */
class ConsoleScale : public QWidget {
	Q_OBJECT
public:
	explicit ConsoleScale(Qt::Orientation o, QWidget *parent = nullptr);
	QSize sizeHint() const override;

protected:
	void paintEvent(QPaintEvent *) override;

private:
	Qt::Orientation orient;
};

/* Fader with a metal cap. value(): position 0..FADER_PRECISION along the fader law.
 * Click or drag anywhere on the track; wheel: ±0.02; double-click: 0 dB. */
class ConsoleFader : public VolumeSlider {
	Q_OBJECT
public:
	ConsoleFader(obs_fader_t *fader, Qt::Orientation o, bool master = false, QWidget *parent = nullptr);
	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	void mouseReleaseEvent(QMouseEvent *) override;
	void mouseDoubleClickEvent(QMouseEvent *) override;
	void wheelEvent(QWheelEvent *) override;

private:
	bool master;
	bool dragging = false;
	int PosFromPoint(const QPointF &pt) const;
};

/* Ivory scribble tape with the source name, slightly tilted per channel */
class TapeLabel : public OBSSourceLabel {
	Q_OBJECT
public:
	TapeLabel(const obs_source_t *source, QWidget *parent = nullptr);
	void SetChannel(int index)
	{
		tilt = ((index * 37) % 5 - 2) * 0.35;
		update();
	}
	void SetAlignLeft(bool left) { alignLeft = left; }
	/* modern look: the name sits on a band in the track colour (invalid: plain grey band) */
	void SetBand(const QColor &c)
	{
		if (c == band)
			return;
		band = c;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override;

private:
	qreal tilt = 0.0;
	bool alignLeft = false;
	QColor band;
};

/* Console key: dark key when off, a lit lamp (red MUTE, amber SOLO, green MON) when on */
class LampKey : public QPushButton {
	Q_OBJECT
public:
	enum Kind { Mute, Solo, Mon, Route };
	LampKey(Kind kind, const QString &text, QWidget *parent = nullptr);

protected:
	void paintEvent(QPaintEvent *) override;

private:
	Kind kind;
};

/* Master: tape, L/R meters of the program mix (after the master gain), master fader
 * (libobs master gain on every output mix), readout and MUTE. */
class MasterStrip : public QWidget {
	Q_OBJECT
public:
	/* smallest mixer area: strips never squeeze below the design's 120 px fader zone */
	static constexpr int kMinStripHeight = 330; /* at zoom 1 */
	static constexpr int kMinRowsHeight = 2 * 46 + 54;
	explicit MasterStrip(QWidget *parent = nullptr);
	void SetOrientation(Qt::Orientation o);
	void SetPfl(bool on);
	/* MASTER bus FX key (DAW build): shown once a provider is set. The provider returns the
	 * number of FX and how many of them are on, and their names for the tooltip. */
	struct FxState {
		int count = 0;
		int on = 0;
		QString names;
	};
	void SetFxProvider(std::function<FxState()> provider);
	/* DAW build: the strip is the MASTER bus (meter, fader and MUTE of that source, i.e. the
	 * tracks with Master send); without a provider it is libobs' overall master gain. */
	void SetBusProvider(std::function<OBSSource()> provider);
	/* MON key (DAW build): headphones = MASTER. Shown with the bus provider. */
	void SetMon(bool on);
	~MasterStrip();

signals:
	void FxClicked();
	void MonToggled(bool on);

protected:
	void showEvent(QShowEvent *) override;
	void hideEvent(QHideEvent *) override;
	void paintEvent(QPaintEvent *) override;
	void resizeEvent(QResizeEvent *) override;
	void mousePressEvent(QMouseEvent *) override;
	void mouseMoveEvent(QMouseEvent *) override;
	void mouseReleaseEvent(QMouseEvent *) override;
	void mouseDoubleClickEvent(QMouseEvent *) override;
	void wheelEvent(QWheelEvent *) override;

private:
	Qt::Orientation orient = Qt::Vertical;
	double volDb = 0.0;
	bool muted = false;
	bool dragging = false;
	float level[2] = {-120.0f, -120.0f}, peak[2] = {-120.0f, -120.0f};
	float shownLevel[2] = {1.0e9f, 1.0e9f}, shownPeak[2] = {1.0e9f, 1.0e9f}; /* last repainted */
	qint64 peakTime[2] = {0, 0};
	qint64 lastTick = 0;
	QTimer timer;
	LampKey *muteKey;
	LampKey *monKey;
	LampKey *fxKey;
	std::function<FxState()> fxProvider;
	std::function<OBSSource()> busProvider;
	OBSWeakSource busWeak;
	obs_volmeter_t *busMeter = nullptr;
	std::atomic<float> busPeak[2] = {-1.0f, -1.0f}; /* linear; -1 = nothing new */
	int busPoll = 0;
	double decayRate = 0.0; /* Settings > Audio meter decay, re-read every ~0.5 s */
	int decayPoll = 0;
	void AttachBus();
	void SyncFromBus();
	static void BusMeterCallback(void *param, const float magnitude[MAX_AUDIO_CHANNELS],
				     const float peak[MAX_AUDIO_CHANNELS], const float input_peak[MAX_AUDIO_CHANNELS]);
	int fxPoll = 0;
	void RefreshFx();
	QRect fxRect;
	QRect tapeRect, scaleRect, meterRect[2], faderRect, readoutRect, numberRect;

	void Tick();
	void ApplyZoom();
	double z = 1.0; /* painter scale (vertical); layout runs in unscaled coordinates */
	QRect ToDevice(const QRect &r) const;
	void Apply();
	void Save();
	void DoLayout();
	void SetFromPoint(const QPointF &pt);
};

/* Monitor header: PREVIEW / PROGRAM tag, scene name and a tally lamp (ON AIR red while
 * streaming, PVW green in studio mode) */
class MonitorHeader : public QWidget {
	Q_OBJECT
public:
	enum Kind { Program, Preview };
	explicit MonitorHeader(QWidget *parent = nullptr);
	void Set(Kind kind, const QString &scene);
	QSize sizeHint() const override { return QSize(300, 22); }

protected:
	void paintEvent(QPaintEvent *) override;

private:
	Kind kind = Program;
	QString scene;
	bool lit = false;
	QTimer poll;
};

/* LANG 3-position slide switch: 한 / EN / MIX */
class LangSwitch : public QWidget {
	Q_OBJECT
public:
	explicit LangSwitch(QWidget *parent = nullptr);
	QSize sizeHint() const override { return QSize(3 * 38, 22); }
	int Index() const { return index; }
	void SetIndex(int i)
	{
		index = i;
		update();
	}
signals:
	void Picked(int index);

protected:
	void paintEvent(QPaintEvent *) override;
	void mousePressEvent(QMouseEvent *) override;

private:
	int index = 2;
};

/* walnut side cheek of the console (left or right edge of the main window) */
class WoodCheek : public QWidget {
	Q_OBJECT
public:
	WoodCheek(bool right, QWidget *parent);

protected:
	void paintEvent(QPaintEvent *) override;

private:
	bool right;
	QPixmap wood;
};

/* keeps the two cheeks on the main window's edges (22 px contents margins) */
class CheekFrame : public QObject {
	Q_OBJECT
public:
	explicit CheekFrame(QWidget *window);

protected:
	bool eventFilter(QObject *obj, QEvent *event) override;

private:
	QWidget *window;
	WoodCheek *left, *right;
	void Place();
	void ApplySkin(); /* cheeks only with the vintage theme */
};
