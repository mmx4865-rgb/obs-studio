/******************************************************************************
    StudioPulse: "Add platform docks".

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "OBSPlatformDocks.hpp"

#include <OBSApp.hpp>

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QUrl>
#include <QVBoxLayout>

enum { P_CHZZK, P_SOOP, P_CIME, P_YOUTUBE, P_TWITCH };

const std::vector<OBSPlatformDocks::Platform> &OBSPlatformDocks::Platforms()
{
	static std::vector<Platform> list;
	if (!list.empty())
		return list;
	list = {
		{QTStr("PlatformDocks.Chzzk"),
		 QTStr("PlatformDocks.Chzzk.Id"),
		 QTStr("PlatformDocks.Chzzk.IdHint"),
		 "",
		 "",
		 {{QTStr("PlatformDocks.Chzzk.Chat"), "https://chzzk.naver.com/live/%1/chat", false, true},
		  {QTStr("PlatformDocks.Chzzk.Studio"), "https://studio.chzzk.naver.com/%1/live", false, true}}},
		{QTStr("PlatformDocks.Soop"),
		 QTStr("PlatformDocks.Soop.Id"),
		 QTStr("PlatformDocks.Soop.IdHint"),
		 "",
		 "",
		 {{QTStr("PlatformDocks.Soop.Play"), "https://play.sooplive.co.kr/%1", false, true},
		  {QTStr("PlatformDocks.Soop.Station"), "https://ch.sooplive.co.kr/%1", false, false}}},
		{QTStr("PlatformDocks.Cime"),
		 QTStr("PlatformDocks.Cime.Id"),
		 QTStr("PlatformDocks.Cime.IdHint"),
		 "",
		 "",
		 {{QTStr("PlatformDocks.Cime.Chat"), "https://studio.ci.me/@%1/chat-popup", false, true},
		  {QTStr("PlatformDocks.Cime.Studio"), "https://studio.ci.me/", false, true},
		  {QTStr("PlatformDocks.Cime.Channel"), "https://ci.me/@%1", false, false}}},
		{QTStr("PlatformDocks.YouTube"),
		 QTStr("PlatformDocks.YouTube.Id"),
		 QTStr("PlatformDocks.YouTube.IdHint"),
		 QTStr("PlatformDocks.YouTube.Id2"),
		 QTStr("PlatformDocks.YouTube.Id2Hint"),
		 {{QTStr("PlatformDocks.YouTube.Console"), "https://studio.youtube.com/live/channel/%1/console", false,
		   true},
		  {QTStr("PlatformDocks.YouTube.Chat"),
		   "https://www.youtube.com/live_chat?is_popout=1&dark_theme=1&v=%2", true, true}}},
		{QTStr("PlatformDocks.Twitch"),
		 QTStr("PlatformDocks.Twitch.Id"),
		 QTStr("PlatformDocks.Twitch.IdHint"),
		 "",
		 "",
		 {{QTStr("PlatformDocks.Twitch.Chat"), "https://www.twitch.tv/popout/%1/chat", false, true},
		  {QTStr("PlatformDocks.Twitch.Feed"),
		   "https://dashboard.twitch.tv/popout/u/%1/stream-manager/activity-feed", false, true},
		  {QTStr("PlatformDocks.Twitch.Info"),
		   "https://dashboard.twitch.tv/popout/u/%1/stream-manager/edit-stream-info", false, false},
		  {QTStr("PlatformDocks.Twitch.Stats"), "https://www.twitch.tv/popout/%1/dashboard/live/stats", false,
		   false}}},
	};
	return list;
}

QString OBSPlatformDocks::CleanId(int p, const QString &text)
{
	QString t = text.trimmed();
	if (t.isEmpty())
		return t;
	/* a pasted address: take the ID out of it */
	if (t.contains("://") || t.contains('/')) {
		const QUrl u = QUrl::fromUserInput(t);
		const QString path = u.path();
		const QStringList parts = path.split('/', Qt::SkipEmptyParts);
		QRegularExpressionMatch m;
		switch (p) {
		case P_CHZZK: /* chzzk.naver.com/<id>, /live/<id>, studio.chzzk.naver.com/<id>/... */
			for (const QString &s : parts)
				if (QRegularExpression("^[0-9a-fA-F]{32}$").match(s).hasMatch())
					return s;
			break;
		case P_SOOP: /* ch.sooplive.co.kr/<id>, play.sooplive.co.kr/<id>/<broadNo> */
			if (!parts.isEmpty() && u.host().contains("sooplive")) /* www.sooplive.co.kr/station/<id> */
				return (parts[0] == "station" && parts.size() > 1 ? parts[1] : parts[0]).toLower();
			break;
		case P_YOUTUBE: /* youtube.com/channel/UC..., studio.youtube.com/channel/UC... */
			for (const QString &s : parts)
				if (s.startsWith("UC") && s.size() >= 20)
					return s;
			break;
		case P_CIME: /* ci.me/@<handle>, studio.ci.me/@<handle>/chat-popup */
			for (const QString &s : parts)
				if (s.startsWith('@') && s.size() > 1)
					return s.mid(1);
			break;
		case P_TWITCH: /* twitch.tv/<name> */
			/* twitch.tv/<name>, twitch.tv/popout/<name>/chat, dashboard.twitch.tv/u/<name>/... */
			if (!parts.isEmpty() && parts[0] != "popout" && parts[0] != "u")
				return parts[0].toLower();
			if (parts.size() > 1)
				return parts[1].toLower();
			break;
		}
		return parts.isEmpty() ? t : parts.last();
	}
	if (p == P_CIME && t.startsWith('@'))
		t = t.mid(1);
	if (p == P_TWITCH || p == P_SOOP)
		return t.toLower();
	return t;
}

QString OBSPlatformDocks::MakeUrl(const Preset &p, const QString &id, const QString &id2)
{
	if (id.isEmpty() && p.url.contains("%1"))
		return QString();
	if (p.needs2 && id2.isEmpty())
		return QString();
	QString u = p.url;
	u.replace("%1", QString::fromUtf8(QUrl::toPercentEncoding(id)));
	u.replace("%2", QString::fromUtf8(QUrl::toPercentEncoding(id2)));
	return u;
}

/* YouTube video ID from an ID or a pasted watch / live / studio address */
static QString YouTubeVideoId(const QString &text)
{
	const QString t = text.trimmed();
	if (!t.contains('/') && !t.contains('='))
		return t;
	const QUrl u = QUrl::fromUserInput(t);
	QRegularExpressionMatch m = QRegularExpression("[?&]v=([\\w-]{6,})").match(t);
	if (m.hasMatch())
		return m.captured(1);
	const QStringList parts = u.path().split('/', Qt::SkipEmptyParts);
	for (int i = 0; i + 1 < parts.size(); i++)
		if (parts[i] == "live" || parts[i] == "video" || parts[i] == "shorts")
			return parts[i + 1];
	if (u.host().contains("youtu.be") && !parts.isEmpty())
		return parts[0];
	return parts.isEmpty() ? t : parts.last();
}

int OBSPlatformDocks::PlatformIndex() const
{
	return platform->currentIndex();
}

OBSPlatformDocks::OBSPlatformDocks(QWidget *parent, int startPlatform) : QDialog(parent)
{
	setWindowTitle(QTStr("PlatformDocks.Title"));
	setAttribute(Qt::WA_DeleteOnClose, false);
	setMinimumWidth(620);

	QVBoxLayout *main = new QVBoxLayout(this);

	QLabel *intro = new QLabel(QTStr("PlatformDocks.Intro"));
	intro->setWordWrap(true);
	main->addWidget(intro);

	QFormLayout *form = new QFormLayout();
	platform = new QComboBox();
	for (const Platform &p : Platforms())
		platform->addItem(p.name);
	form->addRow(QTStr("PlatformDocks.Platform"), platform);

	idLabel = new QLabel();
	id = new QLineEdit();
	idHint = new QLabel();
	idHint->setWordWrap(true);
	idHint->setProperty("class", "text-muted");
	form->addRow(idLabel, id);
	form->addRow("", idHint);

	id2Label = new QLabel();
	id2 = new QLineEdit();
	id2Hint = new QLabel();
	id2Hint->setWordWrap(true);
	id2Hint->setProperty("class", "text-muted");
	form->addRow(id2Label, id2);
	form->addRow("", id2Hint);
	main->addLayout(form);

	QGroupBox *docks = new QGroupBox(QTStr("PlatformDocks.Docks"));
	rowsLayout = new QVBoxLayout(docks);
	main->addWidget(docks);

	QGroupBox *custom = new QGroupBox(QTStr("PlatformDocks.Custom"));
	QFormLayout *cf = new QFormLayout(custom);
	customTitle = new QLineEdit();
	customUrl = new QLineEdit();
	customUrl->setPlaceholderText("https://");
	cf->addRow(QTStr("PlatformDocks.Custom.Title"), customTitle);
	cf->addRow(QTStr("PlatformDocks.Custom.Url"), customUrl);
	main->addWidget(custom);

	QLabel *note = new QLabel(QTStr("PlatformDocks.Note"));
	note->setWordWrap(true);
	note->setProperty("class", "text-muted");
	main->addWidget(note);

	QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	buttons->button(QDialogButtonBox::Ok)->setText(QTStr("PlatformDocks.Add"));
	/* multi-output: one platform after another without reopening the menu */
	QPushButton *more = buttons->addButton(QTStr("PlatformDocks.AddMore"), QDialogButtonBox::ActionRole);
	connect(more, &QPushButton::clicked, this, [this] {
		continueAfter = true;
		Accept();
		if (result.isEmpty())
			continueAfter = false;
	});
	main->addWidget(buttons);

	connect(buttons, &QDialogButtonBox::accepted, this, &OBSPlatformDocks::Accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	connect(platform, &QComboBox::currentIndexChanged, this, [this](int) { BuildRows(); });
	connect(id, &QLineEdit::textChanged, this, [this](const QString &) { UpdateUrls(); });
	connect(id2, &QLineEdit::textChanged, this, [this](const QString &) { UpdateUrls(); });

	rowsBox = docks;
	if (startPlatform > 0 && startPlatform < platform->count())
		platform->setCurrentIndex(startPlatform); /* builds the rows */
	else
		BuildRows();
}

void OBSPlatformDocks::BuildRows()
{
	const int p = platform->currentIndex();
	const Platform &pf = Platforms()[p];
	idLabel->setText(pf.idLabel);
	idHint->setText(pf.idHint);
	const bool has2 = !pf.id2Label.isEmpty();
	id2Label->setText(pf.id2Label);
	id2Hint->setText(pf.id2Hint);
	id2Label->setVisible(has2);
	id2->setVisible(has2);
	id2Hint->setVisible(has2);

	for (Row &r : rows) {
		delete r.check;
		delete r.url;
	}
	rows.clear();
	for (const Preset &pr : pf.presets) {
		Row r;
		r.check = new QCheckBox(pr.title);
		r.check->setChecked(pr.checked);
		r.url = new QLineEdit();
		r.url->setPlaceholderText(pr.needs2 ? QTStr("PlatformDocks.NeedsId2") : QTStr("PlatformDocks.NeedsId"));
		rowsLayout->addWidget(r.check);
		rowsLayout->addWidget(r.url);
		const size_t idx = rows.size();
		connect(r.url, &QLineEdit::textEdited, this, [this, idx](const QString &) {
			if (idx < rows.size())
				rows[idx].edited = true;
		});
		rows.push_back(r);
	}
	UpdateUrls();
}

void OBSPlatformDocks::UpdateUrls()
{
	const int p = platform->currentIndex();
	const Platform &pf = Platforms()[p];
	const QString cid = CleanId(p, id->text());
	const QString vid = p == P_YOUTUBE ? YouTubeVideoId(id2->text()) : QString();
	for (size_t i = 0; i < rows.size() && i < pf.presets.size(); i++) {
		if (rows[i].edited)
			continue; /* the user typed an address of their own */
		rows[i].url->setText(MakeUrl(pf.presets[i], cid, vid));
	}
}

void OBSPlatformDocks::Accept()
{
	const Platform &pf = Platforms()[platform->currentIndex()];
	result.clear();
	for (size_t i = 0; i < rows.size(); i++) {
		const QString url = rows[i].url->text().trimmed();
		if (!rows[i].check->isChecked() || url.isEmpty())
			continue;
		result.append({pf.name + " " + pf.presets[i].title, url});
	}
	const QString cu = customUrl->text().trimmed();
	if (!cu.isEmpty()) {
		QString ct = customTitle->text().trimmed();
		if (ct.isEmpty())
			ct = QUrl::fromUserInput(cu).host();
		result.append({ct, QUrl::fromUserInput(cu).toString()});
	}
	if (result.isEmpty()) {
		QMessageBox::information(this, windowTitle(), QTStr("PlatformDocks.Nothing"));
		return;
	}
	accept();
}
