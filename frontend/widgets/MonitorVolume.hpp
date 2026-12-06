/******************************************************************************
    StudioPulse: monitor (headphone) volume - scales only what the monitoring device
    plays; the stream and the recording are not touched.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <QWidget>

class QLabel;
class QSlider;

class MonitorVolume : public QWidget {
	Q_OBJECT
public:
	explicit MonitorVolume(QWidget *parent = nullptr);
	/* the saved level into libobs (at startup, right after the audio is set up) */
	static void ApplySaved();

	static constexpr int kMinDb = -60; /* the bottom of the slider is "off" */

protected:
	bool eventFilter(QObject *obj, QEvent *event) override;

private:
	QLabel *icon;
	QSlider *slider;
	QLabel *readout;
	int lastOn = 0; /* the level the PHONES key brings back */
	void SetDb(double db, bool save);
	void Show(double db);
	/* headphones = MASTER (right-click on PHONES) */
	void SetMasterMode(bool on);
	void ShowMasterMode();
	class QTimer *masterTimer = nullptr;
};
