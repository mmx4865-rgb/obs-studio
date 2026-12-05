/******************************************************************************
    StudioPulse: loudness dock - LUFS of an output track (what is streamed /
    recorded), measured to ITU-R BS.1770-4 / EBU R128.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <utility/LoudnessMeter.hpp>

#include <obs.h>
#include <obs-frontend-api.h>

#include <QTimer>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <vector>

class QCheckBox;
class QComboBox;
class QPushButton;

class LoudnessView;

class LoudnessPanel : public QWidget {
	Q_OBJECT
public:
	explicit LoudnessPanel(QWidget *parent = nullptr);
	~LoudnessPanel();

	void Reset();

private:
	LoudnessMeter meter;
	LoudnessView *view;
	QComboBox *trackBox;
	QComboBox *targetBox;
	QPushButton *resetButton;
	QCheckBox *autoReset;
	QTimer timer;

	/* the raw audio callback of the measured mix */
	size_t mix = 0;
	bool connected = false;
	bool exited = false;
	uint32_t configuredRate = 0;
	enum speaker_layout configuredSpeakers = SPEAKERS_UNKNOWN;
	size_t configuredMix = SIZE_MAX;
	std::atomic<uint64_t> packets{0};
	uint64_t packetsSeen = 0;
	int stalledTicks = 0;

	static void AudioData(void *param, size_t mix_idx, struct audio_data *data);
	static void FrontendEvent(enum obs_frontend_event event, void *param);
	void Connect();
	void Disconnect();
	void Tick();
	void SaveSettings();
};

/* readouts and the short-term / momentary history */
class LoudnessView : public QWidget {
	Q_OBJECT
public:
	explicit LoudnessView(QWidget *parent = nullptr);
	void Push(const LoudnessMeter::Values &v);
	void Clear();
	void SetTarget(double lufs);
	QSize sizeHint() const override { return QSize(360, 230); }
	QSize minimumSizeHint() const override { return QSize(240, 150); }

protected:
	void paintEvent(QPaintEvent *) override;

private:
	static constexpr int kHistory = 1200; /* 2 min at 10 per second */
	LoudnessMeter::Values cur;
	double tpHold = -HUGE_VAL; /* recent true peak, falling back */
	qint64 tpHoldTime = 0;
	std::vector<float> histS, histM; /* ring */
	int histPos = 0, histCount = 0;
	double target = -14.0;
};
