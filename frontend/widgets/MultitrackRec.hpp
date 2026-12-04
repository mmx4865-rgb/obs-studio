/******************************************************************************
    StudioPulse (DAW): multitrack recording controls - the TRK REC / MARK keys on the mixer
    toolbar, the arm key of each track, the settings window and the hotkeys' actions.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <obs.hpp>

#include <QDialog>
#include <QPointer>
#include <QPushButton>
#include <QTimer>

class QLabel;
class QComboBox;
class QLineEdit;
class QCheckBox;
class QListWidget;
class LampKey;

namespace MTRecArm {
/* armed for multitrack recording (private setting "track_rec_arm", saved with the scene
 * collection); a track never set is armed, except bus tracks (they carry the sum of their
 * tracks: recording both would double them) */
bool Armed(obs_source_t *source);
void SetArmed(obs_source_t *source, bool armed);
} // namespace MTRecArm

/* round record-arm key on a track (strip foot / row number) */
class TrackArmKey : public QPushButton {
	Q_OBJECT
public:
	explicit TrackArmKey(obs_source_t *source, QWidget *parent = nullptr);
	void Refresh();

protected:
	void paintEvent(QPaintEvent *) override;

private:
	OBSWeakSource weak;
};

class MultitrackRecUI : public QObject {
	Q_OBJECT
public:
	explicit MultitrackRecUI(QWidget *mainWindow);
	~MultitrackRecUI();
	static MultitrackRecUI *Get(); /* null before the mixer is set up / after shutdown */
	/* a message in the main window's status bar (OBSBasicStatusBar: its showMessage is not virtual) */
	static void ShowStatus(const QString &text, int ms);

	/* TRK REC key, time, MARK key: for the mixer toolbar */
	QWidget *ToolbarWidget();

public slots:
	void Toggle();
	void StartRecording();
	void StopRecording();
	void AddMarker();
	void AddNamedMarker();
	void OpenSettings();

private:
	QWidget *main;
	QPointer<QWidget> bar;
	LampKey *recKey = nullptr;
	LampKey *markKey = nullptr;
	QLabel *timeLabel = nullptr;
	QTimer poll;
	std::string lastDir;
	void Poll();
	void RefreshKeys();
	void KeyMenu();
};

class MultitrackRecSettings : public QDialog {
	Q_OBJECT
public:
	explicit MultitrackRecSettings(QWidget *parent);

private:
	QComboBox *format;
	QLineEdit *path;
	QCheckBox *master;
	QListWidget *tracks;
	std::vector<OBSWeakSource> trackSources;
	void Save();
};
