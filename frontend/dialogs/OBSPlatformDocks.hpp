/******************************************************************************
    StudioPulse: "Add platform docks" - chat / dashboard pages of streaming
    platforms as custom browser docks, from a channel ID.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <QDialog>
#include <QList>
#include <QPair>
#include <QString>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QVBoxLayout;

class OBSPlatformDocks : public QDialog {
	Q_OBJECT

public:
	struct Preset {
		QString title; /* dock name */
		QString url;   /* %1 = main ID, %2 = second ID */
		bool needs2;   /* needs the second ID */
		bool checked;  /* checked by default */
	};
	struct Platform {
		QString name;
		QString idLabel, idHint;
		QString id2Label, id2Hint; /* empty: no second ID */
		std::vector<Preset> presets;
	};

	explicit OBSPlatformDocks(QWidget *parent = nullptr, int startPlatform = 0);

	/* "add and continue": the caller opens the dialog again for the next platform */
	bool ContinueAfter() const { return continueAfter; }
	int PlatformIndex() const;

	/* chosen docks: (title, url) */
	QList<QPair<QString, QString>> Result() const { return result; }

	static const std::vector<Platform> &Platforms();
	/* channel address or ID -> ID (accepts a pasted channel URL) */
	static QString CleanId(int platform, const QString &text);
	static QString MakeUrl(const Preset &p, const QString &id, const QString &id2);

private:
	struct Row {
		QCheckBox *check;
		QLineEdit *url;
		bool edited = false;
	};

	QComboBox *platform;
	QLabel *idLabel, *idHint, *id2Label, *id2Hint;
	QLineEdit *id, *id2;
	QVBoxLayout *rowsLayout;
	QWidget *rowsBox;
	std::vector<Row> rows;
	QLineEdit *customTitle, *customUrl;
	QList<QPair<QString, QString>> result;
	bool continueAfter = false;

	void BuildRows();
	void UpdateUrls();
	void Accept();
};
