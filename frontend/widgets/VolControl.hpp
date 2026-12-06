#pragma once

#include <obs.hpp>

#include <QColor>
#include <QFrame>

#include <memory>
#include <vector>

class OBSSourceLabel;
class TapeLabel;
class LampKey;
class ConsoleScale;
class VolumeMeter;
class VolumeSlider;
class MuteCheckBox;
class QLabel;
class QPushButton;

class VolControl : public QFrame {
	Q_OBJECT

private:
	OBSSource source;
	std::vector<OBSSignal> sigs;
	TapeLabel *nameLabel;
	QLabel *numberLabel = nullptr; /* channel number 01, 02, ... */
	QLabel *inputBadge = nullptr;  /* M1 / M2 / M+: mono input; M1? / -9dB: hints (links) */
	class PeakReadout *peakKey = nullptr; /* highest peak since reset (dB), as on a DAW track; click resets */
	int peakFontPx = 10;
	int volFontPx = 0; /* readout size in its own sheet (strips: follows the zoom); 0 = theme's */
	int volPadPx = 0;
	int badgeFontPx = 9; /* rich text: the size goes in the text itself */
	class QTimer *peakTimer = nullptr;
	int levelCheckTick = 0;
	/* Windows recording level of this input vs unity (dB); 0 = at unity, unknown or not a
	 * Windows input */
	float winLevelOffset = 0.0f;
	float winLevelDb = 0.0f;
	void UpdatePeakReadout(bool force = false);
	void CheckWindowsLevel();
	void InputBadgeLink(const QString &link);
	LampKey *muteKey = nullptr;
	LampKey *soloKey = nullptr;
	QLabel *volLabel;
	VolumeMeter *volMeter;
	VolumeSlider *slider;
	MuteCheckBox *mute;
	QPushButton *config = nullptr;
	QPushButton *monitor = nullptr; /* headphone: monitoring on/off */
	LampKey *routeKey = nullptr;    /* ROUTE: opens the routing window (lit while it sends) */
	class TrackFxBox *fxBox = nullptr;
	QPushButton *folderKey = nullptr; /* bus with tracks in it: fold / unfold them */
	int trackDepth = 0;
	int trackChildren = 0;
	bool trackLast = false;
	bool trackCollapsed = false;
	QColor trackFolderColor;
	void UpdateRouteKey();

	/* One toggle per "Bus Send" filter on this source: turns that send filter on/off. */
	struct BusSendToggle {
		OBSSource filter; /* strong ref: keeps the signal handler alive while connected */
		QPushButton *button = nullptr;
		std::vector<OBSSignal> sigs; /* declared after `filter`, so disconnected first */
	};
	QWidget *busBox = nullptr;
	/* vertical console strip parts resized by the mixer zoom */
	QWidget *zoneWidget = nullptr;
	class QBoxLayout *meterBoxLayout = nullptr;
	QWidget *scaleWidget = nullptr;
	class QBoxLayout *zoneLayout = nullptr;
	class QBoxLayout *keysLayout = nullptr;
	class QBoxLayout *keys2Layout = nullptr;
	class QBoxLayout *rowLayout = nullptr;
	class QBoxLayout *stripLayout = nullptr;
	void ApplyZoom();
	void ApplySkin(); /* theme: name tape on top (vintage) or a colour band at the foot (modern) */
	std::vector<std::unique_ptr<BusSendToggle>> busSends;
	QString busSendsState; /* what bus membership depends on, to relayout only on a change */
	QPoint dragStart;
	bool dragArmed = false;
	int dropSide = 0; /* drag & drop indicator: 0 none, -1 before, 1 after */
	float levelTotal;
	float levelCount;
	OBSFader obs_fader;
	OBSVolMeter obs_volmeter;
	bool vertical;
	QMenu *contextMenu;

	static void OBSVolumeChanged(void *param, float db);
	static void OBSVolumeLevel(void *data, const float magnitude[MAX_AUDIO_CHANNELS],
				   const float peak[MAX_AUDIO_CHANNELS], const float inputPeak[MAX_AUDIO_CHANNELS]);
	static void OBSVolumeMuted(void *data, calldata_t *calldata);
	static void OBSMixersOrMonitoringChanged(void *data, calldata_t *);
	static void OBSFiltersChanged(void *data, calldata_t *);
	static void OBSBusSendChanged(void *data, calldata_t *);

	void EmitConfigClicked();

private slots:
	void UpdateInputBadge();
	void VolumeChanged();
	void VolumeMuted(bool muted);
	void MixersOrMonitoringChanged();
	void RebuildBusSends();
	void RefreshBusSends();

	void SetMuted(bool checked);
	void MuteKeyClicked(bool checked);
	void SoloKeyClicked(bool checked);
	void MonitorClicked(bool checked);
	void SliderChanged(int vol);
	void updateText();

signals:
	void ConfigClicked();
	/* A mixer strip was dropped on this one: move `source` before (or after) this strip. */
	void MoveRequested(OBSSource source, VolControl *target, bool after);

protected:
	void mousePressEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void dragEnterEvent(QDragEnterEvent *event) override;
	void dragMoveEvent(QDragMoveEvent *event) override;
	void dragLeaveEvent(QDragLeaveEvent *event) override;
	void dropEvent(QDropEvent *event) override;
	void paintEvent(QPaintEvent *event) override;
	void changeEvent(QEvent *event) override;

public:
	explicit VolControl(OBSSource source, bool showConfig = false, bool vertical = false);
	~VolControl();

	inline obs_source_t *GetSource() const { return source; }

	void SetMeterDecayRate(qreal q);
	void setPeakMeterType(enum obs_peak_meter_type peakMeterType);

	void EnableSlider(bool enable);
	inline void SetContextMenu(QMenu *cm) { contextMenu = cm; }

	void refreshColors();
	void UpdateMonitorButton();
	inline bool IsVertical() const { return vertical; }
	void SetChannelNumber(int number);
	/* track view (StudioPulse DAW): number, folder depth (0 = top level), the folder's colour,
	 * whether this track is a bus with tracks in it, and whether those are folded away */
	void SetTrackInfo(int number, int depth, const QColor &folderColor, int children, bool collapsed,
			  bool lastInFolder);
	void RefreshTrackColor();

signals:
	void TrackChanged(); /* folder membership / sends changed: the mixer re-lays out */
	void FolderToggled(OBSSource bus);
};
