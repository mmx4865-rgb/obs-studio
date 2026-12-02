/******************************************************************************
    StudioPulse CHZZK chat dock: chat, donations and subscriptions of the
    streamer's own channel through the official CHZZK Open API
    (https://chzzk.gitbook.io/chzzk), and sending chat.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include "websocket-client.hpp"

#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QTextBrowser>
#include <QTimer>
#include <QWidget>

#include <functional>
#include <vector>

class QLabel;
class QLineEdit;
class QPushButton;
class QTcpServer;
class QToolButton;

/* settings and tokens, kept in the plug-in's config folder */
struct ChzzkConfig {
	QString clientId, clientSecret;
	QString accessToken, refreshToken;
	qint64 accessExpires = 0; /* unix seconds */
	QString channelName;
	void load();
	void save() const;
};

class ChzzkChatView : public QTextBrowser {
	Q_OBJECT

public:
	explicit ChzzkChatView(QWidget *parent = nullptr);
	void addLine(const QString &html);
	QVariant loadResource(int type, const QUrl &name) override;
	void wantImage(const QString &key, const QString &url);

private:
	QNetworkAccessManager images;
	QHash<QString, QImage> cache;
	QHash<QString, QString> urls;
	QSet<QString> loading;
	int lines = 0;
};

class ChzzkChatDock : public QWidget {
	Q_OBJECT

public:
	explicit ChzzkChatDock(QWidget *parent = nullptr);
	~ChzzkChatDock() override;
	void Start(); /* OBS finished loading */
	void Stop();  /* OBS exiting */

private:
	using Reply = std::function<void(int status, const QJsonObject &content, const QString &error)>;

	enum State { NotSetUp, LoggedOut, Connecting, Connected, Waiting };

	ChzzkConfig cfg;
	QNetworkAccessManager net;
	WebSocketClient ws;
	State state = NotSetUp;
	QString sessionKey;
	QTimer pingTimer, retryTimer;
	int retryDelay = 2;
	int generation = 0; /* bumps on every (re)connect: late replies of an old one are ignored */
	bool stopped = false;
	/* refresh tokens are single use: one refresh at a time, other callers wait for it */
	bool refreshing = false;
	std::vector<std::function<void(bool)>> refreshWaiters;

	/* login */
	QTcpServer *loginServer4 = nullptr, *loginServer6 = nullptr;
	QString loginState;

	ChzzkChatView *view;
	QLabel *status;
	QLineEdit *input;
	QPushButton *sendButton;
	QToolButton *menuButton;

	void Api(const QString &method, const QString &path, const QJsonObject &body, bool userAuth, Reply cb,
		 bool retried = false);
	void Refresh(std::function<void(bool)> done);
	void Connect();
	void Reconnect(const QString &why);
	void Subscribe(const QString &what);
	void OnSocketText(const QString &text);
	void OnEvent(const QString &name, const QJsonObject &data);
	void SetState(State s, const QString &text = QString());
	void SendChat();
	void ShowSettings();
	void Login();
	void Logout();
	void StopLoginServer();
	void OnLoginRequest(class QTcpSocket *c);
	void System(const QString &text);
	static QString RedirectUri();
};
