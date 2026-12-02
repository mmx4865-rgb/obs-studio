#pragma once

#include <obs.hpp>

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
	QLabel *typeLabel = nullptr;   /* source type id under the tape */
	QLabel *numberLabel = nullptr; /* channel number 01, 02, ... */
	LampKey *muteKey = nullptr;
	LampKey *soloKey = nullptr;
	QLabel *volLabel;
	VolumeMeter *volMeter;
	VolumeSlider *slider;
	MuteCheckBox *mute;
	QPushButton *config = nullptr;
	QPushButton *monitor = nullptr; /* headphone: monitoring on/off */

	/* One toggle per "Bus Send" filter on this source: turns that send filter on/off. */
	struct BusSendToggle {
		OBSSource filter; /* strong ref: keeps the signal handler alive while connected */
		QPushButton *button = nullptr;
		std::vector<OBSSignal> sigs; /* declared after `filter`, so disconnected first */
	};
	QWidget *busBox = nullptr;
	/* vertical console strip parts resized by the mixer zoom */
	QWidget *zoneWidget = nullptr;
	QWidget *scaleWidget = nullptr;
	class QBoxLayout *zoneLayout = nullptr;
	class QBoxLayout *keysLayout = nullptr;
	class QBoxLayout *stripLayout = nullptr;
	QString typeText;
	void ApplyZoom();
	std::vector<std::unique_ptr<BusSendToggle>> busSends;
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
};
