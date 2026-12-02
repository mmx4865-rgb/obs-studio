/******************************************************************************
    StudioPulse CHZZK chat dock (official CHZZK Open API).

    Flow: OAuth login in the browser (redirect to a local port) -> access /
    refresh token -> GET /open/v1/sessions/auth (socket URL) -> Socket.IO
    (Engine.IO 3) over WebSocket -> SYSTEM "connected" gives the session key
    -> subscribe chat / donation / subscription -> events arrive on the socket.
    Chat is sent with POST /open/v1/chats/send.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "platform-chat.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>

#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMainWindow>
#include <QMenu>
#include <QNetworkReply>
#include <QProcess>
#include <QPushButton>
#include <QRandomGenerator>
#include <QScrollBar>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTextBlock>
#include <QTextCursor>
#include <QToolButton>
#include <QUrlQuery>
#include <QVBoxLayout>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("platform-chat", "en-US")

#define T(x) Tr(x)

/* ---------------------------------------------------------------------------------------- */
/* endpoints (environment overrides are for tests against a local mock server)              */

static QString Env(const char *name, const char *def)
{
	const QByteArray v = qgetenv(name);
	return v.isEmpty() ? QString::fromUtf8(def) : QString::fromUtf8(v);
}
static ChatPlatform Chzzk()
{
	return {"chzzk", Env("CHZZK_OPENAPI_BASE", "https://openapi.chzzk.naver.com"),
		Env("CHZZK_AUTH_URL", "https://chzzk.naver.com/account-interlock"), true};
}
static ChatPlatform Cime()
{
	return {"cime", Env("CIME_OPENAPI_BASE", "https://ci.me/api/openapi"),
		Env("CIME_AUTH_URL", "https://ci.me/auth/openapi/account-interlock"), false};
}
static quint16 RedirectPort()
{
	return (quint16)Env("CHZZK_REDIRECT_PORT", "39811").toUInt();
}
QString ChzzkChatDock::RedirectUri() const
{
	return QString("http://localhost:%1/%2/callback").arg(RedirectPort()).arg(pf.id);
}

QString ChzzkChatDock::Tr(const QByteArray &key) const
{
	const char *out = nullptr;
	if (obs_module_get_string((pf.id.toUtf8() + "." + key).constData(), &out))
		return QString::fromUtf8(out);
	return QString::fromUtf8(obs_module_text(key.constData()));
}

/* ---------------------------------------------------------------------------------------- */
/* config                                                                                   */

static QString ConfigPath(const QString &file)
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *p = obs_module_config_path(file.toUtf8().constData());
	QString s = QString::fromUtf8(p ? p : "");
	bfree(p);
	return s;
}

void ChzzkConfig::load()
{
	obs_data_t *d = obs_data_create_from_json_file(ConfigPath(file).toUtf8().constData());
	if (!d)
		return;
	clientId = obs_data_get_string(d, "client_id");
	clientSecret = obs_data_get_string(d, "client_secret");
	accessToken = obs_data_get_string(d, "access_token");
	refreshToken = obs_data_get_string(d, "refresh_token");
	accessExpires = obs_data_get_int(d, "access_expires");
	channelName = obs_data_get_string(d, "channel_name");
	obs_data_release(d);
}

void ChzzkConfig::save() const
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "client_id", clientId.toUtf8().constData());
	obs_data_set_string(d, "client_secret", clientSecret.toUtf8().constData());
	obs_data_set_string(d, "access_token", accessToken.toUtf8().constData());
	obs_data_set_string(d, "refresh_token", refreshToken.toUtf8().constData());
	obs_data_set_int(d, "access_expires", accessExpires);
	obs_data_set_string(d, "channel_name", channelName.toUtf8().constData());
	obs_data_save_json_safe(d, ConfigPath(file).toUtf8().constData(), "tmp", "bak");
	obs_data_release(d);
}

/* ---------------------------------------------------------------------------------------- */
/* chat view: HTML lines, emoji images downloaded on demand                                 */

ChzzkChatView::ChzzkChatView(QWidget *parent) : QTextBrowser(parent)
{
	setOpenLinks(false);
	setReadOnly(true);
	document()->setDefaultStyleSheet(".t{color:#888}.sys{color:#8a8}"
					 ".don{background:#3a2f12;color:#ffd77a}"
					 ".sub{background:#1d2a3d;color:#9fd0ff}");
}

void ChzzkChatView::addLine(const QString &html)
{
	QScrollBar *sb = verticalScrollBar();
	const bool atBottom = sb->value() >= sb->maximum() - 4;
	append(html);
	if (++lines > 400) {
		QTextCursor c(document()->firstBlock());
		c.select(QTextCursor::BlockUnderCursor);
		c.removeSelectedText();
		c.deleteChar();
		lines--;
	}
	if (atBottom)
		sb->setValue(sb->maximum());
}

QVariant ChzzkChatView::loadResource(int type, const QUrl &name)
{
	if (type == QTextDocument::ImageResource && name.scheme() == "emoji") {
		auto it = cache.find(name.path());
		if (it != cache.end())
			return *it;
		QImage blank(1, 22, QImage::Format_ARGB32);
		blank.fill(Qt::transparent);
		return blank;
	}
	return QTextBrowser::loadResource(type, name);
}

void ChzzkChatView::wantImage(const QString &key, const QString &url)
{
	if (cache.contains(key) || loading.contains(key) || !url.startsWith("http"))
		return;
	if (cache.size() > 1000)
		cache.clear();
	loading.insert(key);
	QNetworkReply *r = images.get(QNetworkRequest(QUrl(url)));
	connect(r, &QNetworkReply::finished, this, [this, r, key] {
		r->deleteLater();
		loading.remove(key);
		QImage img;
		if (r->error() == QNetworkReply::NoError && img.loadFromData(r->readAll()) && !img.isNull()) {
			img = img.scaledToHeight(22, Qt::SmoothTransformation);
			cache.insert(key, img);
			document()->addResource(QTextDocument::ImageResource, QUrl("emoji:" + key), img);
			document()->markContentsDirty(0, document()->characterCount());
			viewport()->update();
		}
	});
}

/* ---------------------------------------------------------------------------------------- */
/* dock                                                                                     */

ChzzkChatDock::ChzzkChatDock(const ChatPlatform &platform, QWidget *parent) : QWidget(parent), pf(platform), ws(this)
{
	cfg.file = pf.id + ".json";
	QVBoxLayout *l = new QVBoxLayout(this);
	l->setContentsMargins(4, 4, 4, 4);
	l->setSpacing(4);

	QHBoxLayout *top = new QHBoxLayout();
	status = new QLabel();
	status->setWordWrap(true);
	menuButton = new QToolButton();
	menuButton->setText(T("Menu"));
	menuButton->setPopupMode(QToolButton::InstantPopup);
	QMenu *menu = new QMenu(menuButton);
	menu->addAction(T("Settings"), this, &ChzzkChatDock::ShowSettings);
	menu->addAction(T("Login"), this, &ChzzkChatDock::Login);
	menu->addAction(T("Reconnect"), this, [this] {
		retryDelay = 2;
		Connect();
	});
	menu->addAction(T("Clear"), this, [this] { view->clear(); });
	menu->addSeparator();
	menu->addAction(T("Logout"), this, &ChzzkChatDock::Logout);
	menuButton->setMenu(menu);
	top->addWidget(status, 1);
	top->addWidget(menuButton);
	l->addLayout(top);

	view = new ChzzkChatView();
	l->addWidget(view, 1);

	QHBoxLayout *bottom = new QHBoxLayout();
	input = new QLineEdit();
	input->setMaxLength(100); /* API limit */
	input->setPlaceholderText(T("InputHint"));
	sendButton = new QPushButton(T("Send"));
	bottom->addWidget(input, 1);
	bottom->addWidget(sendButton);
	l->addLayout(bottom);

	connect(sendButton, &QPushButton::clicked, this, &ChzzkChatDock::SendChat);
	connect(input, &QLineEdit::returnPressed, this, &ChzzkChatDock::SendChat);

	pingTimer.setInterval(pf.socketIo ? 25000 : 50000);
	connect(&pingTimer, &QTimer::timeout, this, [this] {
		/* Engine.IO 3: the client pings; CIME: {"type":"PING"} about once a minute */
		ws.sendText(pf.socketIo ? QString("2") : QString("{\"type\":\"PING\"}"));
	});
	connect(&ws, &WebSocketClient::opened, this, [this] {
		socketOpened = true;
		if (pf.socketIo)
			return; /* waits for SYSTEM "connected" */
		/* CIME: the session key is in the socket URL; subscriptions stay for the session */
		sessionKey = QUrlQuery(QUrl(sessionUrl)).queryItemValue("sessionKey");
		retryDelay = 2;
		pingTimer.start();
		SetState(Connected);
		System(T("Connected").arg(cfg.channelName));
		if (sessionFresh) {
			sessionFresh = false;
			Subscribe("chat");
			Subscribe("donation");
			Subscribe("subscription");
		}
		if (qEnvironmentVariableIsSet("CHZZK_TEST_SEND")) /* tests: no typing */
			QTimer::singleShot(3000, this, [this] {
				input->setText(qEnvironmentVariable("CHZZK_TEST_SEND"));
				SendChat();
			});
	});
	retryTimer.setSingleShot(true);
	connect(&retryTimer, &QTimer::timeout, this, &ChzzkChatDock::Connect);
	connect(&ws, &WebSocketClient::textMessage, this, &ChzzkChatDock::OnSocketText);
	connect(&ws, &WebSocketClient::closed, this, [this](const QString &why) {
		pingTimer.stop();
		if (!socketOpened)
			sessionUrl.clear(); /* the session may have expired: ask for a new one */
		if (!stopped && state != LoggedOut && state != NotSetUp)
			Reconnect(why);
	});

	cfg.load();
	SetState(cfg.clientId.isEmpty() ? NotSetUp : cfg.refreshToken.isEmpty() ? LoggedOut : Waiting);
}

ChzzkChatDock::~ChzzkChatDock()
{
	StopLoginServer();
}

void ChzzkChatDock::Start()
{
	stopped = false;
	if (!cfg.clientId.isEmpty() && !cfg.refreshToken.isEmpty())
		Connect();
	else if (!cfg.clientId.isEmpty() && qEnvironmentVariableIsSet("CHZZK_TEST_AUTOLOGIN"))
		Login(); /* tests: no clicking */
}

void ChzzkChatDock::Stop()
{
	stopped = true;
	generation++;
	retryTimer.stop();
	pingTimer.stop();
	ws.close();
	StopLoginServer();
}

void ChzzkChatDock::SetState(State s, const QString &text)
{
	state = s;
	QString t = text;
	if (t.isEmpty()) {
		switch (s) {
		case NotSetUp:
			t = T("Status.NotSetUp");
			break;
		case LoggedOut:
			t = T("Status.LoggedOut");
			break;
		case Connecting:
			t = T("Status.Connecting");
			break;
		case Connected:
			t = T("Status.Connected").arg(cfg.channelName.toHtmlEscaped());
			break;
		case Waiting:
			t = T("Status.Waiting");
			break;
		}
	}
	status->setText(t);
	const bool canSend = s == Connected;
	input->setEnabled(canSend);
	sendButton->setEnabled(canSend);
}

void ChzzkChatDock::System(const QString &text)
{
	view->addLine("<span class=\"sys\">" + text.toHtmlEscaped() + "</span>");
}

/* ---------------------------------------------------------------------------------------- */
/* REST                                                                                     */

void ChzzkChatDock::Api(const QString &method, const QString &path, const QJsonObject &body, bool userAuth, Reply cb,
			bool retried)
{
	QNetworkRequest req(QUrl(pf.apiBase + path));
	req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
	req.setRawHeader("User-Agent", "StudioPulse");
	if (userAuth) {
		req.setRawHeader("Authorization", ("Bearer " + cfg.accessToken).toUtf8());
	} else {
		req.setRawHeader("Client-Id", cfg.clientId.toUtf8());
		req.setRawHeader("Client-Secret", cfg.clientSecret.toUtf8());
	}
	req.setTransferTimeout(15000);
	const QByteArray data = QJsonDocument(body).toJson(QJsonDocument::Compact);
	QNetworkReply *r;
	if (method == "GET")
		r = net.get(req);
	else if (method == "PUT")
		r = net.put(req, data);
	else
		r = net.post(req, data);

	const int gen = generation;
	connect(r, &QNetworkReply::finished, this, [=] {
		r->deleteLater();
		const int http = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
		const QJsonObject o = QJsonDocument::fromJson(r->readAll()).object();
		/* success: {code, message, content}; CIME errors: {statusCode, message, error} */
		int code = o.value("code").toInt(o.value("statusCode").toInt(http));
		if (http && http != 200)
			code = http;
		if (code == 401 && userAuth && !retried && !cfg.refreshToken.isEmpty()) {
			/* access token expired (1 day): refresh once and repeat */
			Refresh([=](bool ok) {
				if (ok)
					Api(method, path, body, userAuth, cb, true);
				else
					cb(401, QJsonObject(), "INVALID_TOKEN");
			});
			return;
		}
		if (gen != generation && path.startsWith("/open/v1/sessions"))
			return; /* belongs to an earlier connection */
		QString err;
		if (code != 200) {
			err = o.value("message").toString();
			if (err.isEmpty())
				err = r->errorString();
		}
		cb(code ? code : (r->error() == QNetworkReply::NoError ? 200 : 0), o.value("content").toObject(), err);
	});
}

static qint64 ExpiresIn(const QJsonValue &v)
{
	qint64 s = v.isString() ? v.toString().toLongLong() : (qint64)v.toDouble();
	return s > 0 ? s : 86400;
}

void ChzzkChatDock::Refresh(std::function<void(bool)> done)
{
	refreshWaiters.push_back(std::move(done));
	if (refreshing)
		return;
	refreshing = true;
	const QString usedToken = cfg.refreshToken;
	auto finish = [this](bool ok) {
		refreshing = false;
		auto waiters = std::move(refreshWaiters);
		refreshWaiters.clear();
		for (auto &w : waiters)
			w(ok);
	};
	QJsonObject b{{"grantType", "refresh_token"},
		      {"refreshToken", cfg.refreshToken},
		      {"clientId", cfg.clientId},
		      {"clientSecret", cfg.clientSecret}};
	Api("POST", "/auth/v1/token", b, false, [=](int code, const QJsonObject &c, const QString &err) {
		if (code == 200 && !c.value("accessToken").toString().isEmpty()) {
			cfg.accessToken = c.value("accessToken").toString();
			/* refresh tokens are single use: keep the new one */
			if (!c.value("refreshToken").toString().isEmpty())
				cfg.refreshToken = c.value("refreshToken").toString();
			cfg.accessExpires = QDateTime::currentSecsSinceEpoch() + ExpiresIn(c.value("expiresIn"));
			cfg.save();
			finish(true);
			return;
		}
		blog(LOG_WARNING, "[platform-chat] %s: token refresh failed: %d %s", pf.id.toUtf8().constData(), code,
		     err.toUtf8().constData());
		if ((code == 400 || code == 401) && cfg.refreshToken == usedToken) {
			/* refresh token expired (30 days) or revoked: log in again */
			cfg.accessToken.clear();
			cfg.refreshToken.clear();
			cfg.save();
			SetState(LoggedOut, T("Status.LoginAgain"));
		}
		finish(false);
	});
}

/* ---------------------------------------------------------------------------------------- */
/* connection                                                                               */

void ChzzkChatDock::Connect()
{
	retryTimer.stop();
	pingTimer.stop();
	const int gen = ++generation;
	sessionKey.clear();
	ws.close();
	if (cfg.clientId.isEmpty()) {
		SetState(NotSetUp);
		return;
	}
	if (cfg.refreshToken.isEmpty()) {
		SetState(LoggedOut);
		return;
	}
	SetState(Connecting);

	socketOpened = false;
	auto openSession = [=] {
		if (gen != generation)
			return;
		/* CIME: reconnect to the same session for up to 12 hours (subscriptions stay) */
		if (!pf.socketIo && !sessionUrl.isEmpty() &&
		    QDateTime::currentSecsSinceEpoch() - sessionCreated < 11 * 3600) {
			ws.open(QUrl(sessionUrl));
			return;
		}
		Api("GET", "/open/v1/users/me", QJsonObject(), true,
		    [=](int code, const QJsonObject &c, const QString &) {
			    if (gen != generation)
				    return;
			    if (code == 200) {
				    cfg.channelName = c.value("channelName").toString();
				    cfg.save();
			    }
			    Api("GET", "/open/v1/sessions/auth", QJsonObject(), true,
				[=](int code2, const QJsonObject &c2, const QString &err2) {
					if (gen != generation)
						return;
					const QString u = c2.value("url").toString();
					if (code2 != 200 || u.isEmpty()) {
						if (state != LoggedOut)
							Reconnect(QString("session %1 %2").arg(code2).arg(err2));
						return;
					}
					if (!pf.socketIo) {
						/* CIME: wss://host/?type=OPENAPI_SESSION&sessionKey=... as is */
						sessionUrl = u;
						sessionCreated = QDateTime::currentSecsSinceEpoch();
						sessionFresh = true;
						ws.open(QUrl(u));
						return;
					}
					/* "https://host:443?auth=..." -> Socket.IO 2 (Engine.IO 3) over WebSocket */
					QUrl su(u);
					su.setScheme(su.scheme() == "http" ? "ws" : "wss");
					if (su.path().isEmpty() || su.path() == "/")
						su.setPath("/socket.io/");
					QUrlQuery q(su);
					q.addQueryItem("EIO", "3");
					q.addQueryItem("transport", "websocket");
					su.setQuery(q);
					ws.open(su);
				});
		    });
	};

	if (cfg.accessToken.isEmpty() || cfg.accessExpires < QDateTime::currentSecsSinceEpoch() + 300) {
		Refresh([=](bool ok) {
			if (ok)
				openSession();
			else if (state != LoggedOut && gen == generation)
				Reconnect("token refresh failed");
		});
	} else {
		openSession();
	}
}

void ChzzkChatDock::Reconnect(const QString &why)
{
	if (stopped)
		return;
	blog(LOG_INFO, "[platform-chat] %s: connection closed (%s), retrying in %d s", pf.id.toUtf8().constData(),
	     why.toUtf8().constData(), retryDelay);
	if (state == Connected)
		System(T("Disconnected"));
	SetState(Waiting, T("Status.Retry").arg(retryDelay));
	retryTimer.start(retryDelay * 1000);
	retryDelay = std::min(retryDelay * 2, 60);
}

void ChzzkChatDock::Subscribe(const QString &what)
{
	const QString key = sessionKey;
	QUrlQuery q;
	q.addQueryItem("sessionKey", key);
	Api("POST", "/open/v1/sessions/events/subscribe/" + what + "?" + q.toString(QUrl::FullyEncoded),
	    pf.socketIo ? QJsonObject{{"sessionKey", key}} : QJsonObject(), true,
	    [=](int code, const QJsonObject &, const QString &err) {
		    if (code == 200)
			    return; /* SYSTEM "subscribed" follows */
		    blog(LOG_WARNING, "[platform-chat] %s: subscribe %s: %d %s", pf.id.toUtf8().constData(),
			 what.toUtf8().constData(), code, err.toUtf8().constData());
		    if (code == 403)
			    System(T("NoScope." + what.toUtf8()));
		    else if (what == "chat") {
			    sessionUrl.clear();
			    Reconnect("subscribe failed");
		    }
	    });
}

void ChzzkChatDock::OnSocketText(const QString &text)
{
	if (text.isEmpty())
		return;
	if (!pf.socketIo) {
		/* CIME: {"event": "CHAT" | "DONATION" | "SUBSCRIPTION" | ..., "data": {...}}, {"action":"PONG"} */
		const QJsonObject o = QJsonDocument::fromJson(text.toUtf8()).object();
		const QString ev = o.value("event").toString();
		if (!ev.isEmpty())
			OnEvent(ev, o.value("data").toObject());
		return;
	}
	const QChar t = text[0];
	if (t == '0') { /* Engine.IO open: ping interval */
		const QJsonObject o = QJsonDocument::fromJson(text.mid(1).toUtf8()).object();
		const int iv = o.value("pingInterval").toInt(25000);
		pingTimer.start(std::max(iv, 5000));
		return;
	}
	if (t == '3' || t == '6')
		return; /* pong / noop */
	if (t == '1') {
		ws.close();
		return;
	}
	if (t != '4' || text.size() < 2)
		return;
	const QChar s = text[1];
	if (s == '1' || s == '4') { /* Socket.IO disconnect / error */
		blog(LOG_WARNING, "[platform-chat] chzzk: socket.io %s", text.left(200).toUtf8().constData());
		ws.close();
		return;
	}
	if (s != '2')
		return;
	/* 42["EVENT", data] (data: object or a JSON string) */
	int start = 2;
	while (start < text.size() && text[start] != '[')
		start++; /* skip an optional namespace/ack id */
	const QJsonArray a = QJsonDocument::fromJson(text.mid(start).toUtf8()).array();
	if (a.isEmpty())
		return;
	const QString name = a.at(0).toString();
	QJsonValue v = a.at(1);
	QJsonObject data = v.isString() ? QJsonDocument::fromJson(v.toString().toUtf8()).object() : v.toObject();
	OnEvent(name, data);
}

static QString NickColor(const QString &nick)
{
	static const char *colors[] = {"#7fc8ff", "#ff9f7f", "#b5e48c", "#f7a8ff", "#ffd166",
				       "#9be7ff", "#ffadad", "#caffbf", "#bdb2ff", "#ffc6ff"};
	return colors[qHash(nick) % (sizeof(colors) / sizeof(colors[0]))];
}

static QString WithEmojis(ChzzkChatView *view, const QString &content, const QJsonObject &emojis)
{
	QString html = content.toHtmlEscaped();
	for (auto it = emojis.begin(); it != emojis.end(); ++it) {
		const QString key = it.key();
		const QString esc = key.toHtmlEscaped();
		/* CHZZK: {:key:}; CIME: :channel-name: (the map key may carry the colons itself) */
		QString tag = "{:" + esc + ":}";
		if (!html.contains(tag))
			tag = esc.startsWith(':') && esc.endsWith(':') ? esc : ":" + esc + ":";
		if (!html.contains(tag))
			continue;
		const QString safe = QString::fromUtf8(QUrl::toPercentEncoding(key));
		view->wantImage(safe, it.value().toString());
		html.replace(tag, "<img src=\"emoji:" + safe + "\" height=\"22\">");
	}
	return html;
}

void ChzzkChatDock::OnEvent(const QString &name, const QJsonObject &d)
{
	if (name == "SYSTEM") {
		const QString type = d.value("type").toString();
		const QJsonObject data = d.value("data").toObject();
		if (type == "connected") {
			sessionKey = data.value("sessionKey").toString();
			retryDelay = 2;
			SetState(Connected);
			System(T("Connected").arg(cfg.channelName));
			if (qEnvironmentVariableIsSet("CHZZK_TEST_SEND")) /* tests: no typing */
				QTimer::singleShot(3000, this, [this] {
					input->setText(qEnvironmentVariable("CHZZK_TEST_SEND"));
					SendChat();
				});
			Subscribe("chat");
			Subscribe("donation");
			Subscribe("subscription");
		} else if (type == "revoked") {
			System(T("Revoked"));
		}
		return;
	}

	/* CHZZK: messageTime in ms; CIME: ISO 8601 */
	const QJsonValue mt = d.value("messageTime");
	QDateTime when = mt.isString() ? QDateTime::fromString(mt.toString(), Qt::ISODateWithMs)
				       : QDateTime::fromMSecsSinceEpoch(mt.toVariant().toLongLong());
	if (!when.isValid() || when.toMSecsSinceEpoch() <= 0)
		when = QDateTime::currentDateTime();
	const QString time = when.toLocalTime().toString("HH:mm");

	if (name == "CHAT") {
		const QJsonObject p = d.value("profile").toObject();
		const QString nick = p.value("nickname").toString();
		const QString role = d.value("userRoleCode").toString();
		const bool streamer = role == "streamer" || (!d.value("senderChannelId").toString().isEmpty() &&
							     d.value("senderChannelId") == d.value("channelId"));
		QString mark;
		if (streamer)
			mark = "👑 ";
		else if (role == "streaming_channel_manager" || role == "streaming_chat_manager")
			mark = "🛡 ";
		const QString color = streamer ? "#ffd166" : NickColor(nick);
		view->addLine(
			QString("<span class=\"t\">%1</span> %2<b style=\"color:%3\">%4</b> %5")
				.arg(time, mark, color, nick.toHtmlEscaped(),
				     WithEmojis(view, d.value("content").toString(), d.value("emojis").toObject())));
	} else if (name == "DONATION") {
		const QString nick = d.value("donatorNickname").toString();
		qlonglong amount = d.value("payAmountNumber").toVariant().toLongLong();
		if (amount <= 0)
			amount = d.value("payAmount").toVariant().toString().remove(',').toLongLong();
		const QString type = d.value("donationType").toString();
		const QString kind = type == "VIDEO"      ? T("Donation.Video")
				     : type == "CHEERING" ? T("Donation.Cheering")
							  : T("Donation.Chat");
		const QString text = WithEmojis(view, d.value("donationText").toString(), d.value("emojis").toObject());
		view->addLine(QString("<table width=\"100%\" class=\"don\" cellpadding=\"4\"><tr><td>💰 <b>%1</b> %2 "
				      "<b>%3</b> (%4)%5</td></tr></table>")
				      .arg(nick.isEmpty() ? T("Anonymous") : nick.toHtmlEscaped(), T("Donation.Sent"),
					   QLocale(QLocale::Korean).toString(amount) + T("Currency"), kind,
					   text.isEmpty() ? QString() : "<br>" + text));
	} else if (name == "SUBSCRIPTION") {
		QString nick = d.value("subscriberNickname").toString();
		if (nick.isEmpty())
			nick = d.value("subscriberChannelName").toString(); /* CIME */
		const int month = d.value("month").toInt();
		const QString text =
			WithEmojis(view, d.value("subscriptionText").toString(), d.value("emojis").toObject());
		view->addLine(QString("<table width=\"100%\" class=\"sub\" cellpadding=\"4\"><tr><td>⭐ <b>%1</b> %2%3"
				      "</td></tr></table>")
				      .arg(nick.isEmpty() ? T("Anonymous") : nick.toHtmlEscaped(),
					   T("Subscription.Text")
						   .arg(month)
						   .arg(d.value("tierName").toString().toHtmlEscaped()),
					   text.isEmpty() ? QString() : "<br>" + text));
	}
}

void ChzzkChatDock::SendChat()
{
	const QString msg = input->text().trimmed();
	if (msg.isEmpty() || state != Connected)
		return;
	input->setEnabled(false);
	Api("POST", "/open/v1/chats/send", QJsonObject{{"message", msg}}, true,
	    [=](int code, const QJsonObject &, const QString &err) {
		    input->setEnabled(state == Connected);
		    if (code == 200) {
			    input->clear();
		    } else {
			    System(T(code == 403 ? "NoScope.send" : "SendFailed").arg(err));
		    }
		    input->setFocus();
	    });
}

/* ---------------------------------------------------------------------------------------- */
/* settings and login                                                                       */

void ChzzkChatDock::ShowSettings()
{
	QDialog dlg(this);
	dlg.setWindowTitle(T("Settings.Title"));
	dlg.setMinimumWidth(560);
	QVBoxLayout *l = new QVBoxLayout(&dlg);
	QLabel *help = new QLabel(T("Settings.Help"));
	help->setWordWrap(true);
	help->setOpenExternalLinks(true);
	help->setTextFormat(Qt::RichText);
	l->addWidget(help);
	QFormLayout *f = new QFormLayout();
	QLineEdit *id = new QLineEdit(cfg.clientId);
	QLineEdit *secret = new QLineEdit(cfg.clientSecret);
	secret->setEchoMode(QLineEdit::Password);
	QLineEdit *redirect = new QLineEdit(RedirectUri());
	redirect->setReadOnly(true);
	QPushButton *copy = new QPushButton(T("Settings.Copy"));
	QHBoxLayout *rl = new QHBoxLayout();
	rl->addWidget(redirect, 1);
	rl->addWidget(copy);
	f->addRow("Client ID", id);
	f->addRow("Client Secret", secret);
	f->addRow(T("Settings.Redirect"), rl);
	l->addLayout(f);
	connect(copy, &QPushButton::clicked, &dlg, [this] { QApplication::clipboard()->setText(RedirectUri()); });

	QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Cancel);
	QPushButton *saveLogin = bb->addButton(T("Settings.SaveLogin"), QDialogButtonBox::AcceptRole);
	QPushButton *saveOnly = bb->addButton(T("Settings.Save"), QDialogButtonBox::ApplyRole);
	l->addWidget(bb);
	bool login = false;
	connect(saveLogin, &QPushButton::clicked, &dlg, [&] {
		login = true;
		dlg.accept();
	});
	connect(saveOnly, &QPushButton::clicked, &dlg, &QDialog::accept);
	connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
	if (dlg.exec() != QDialog::Accepted)
		return;

	const QString newId = id->text().trimmed(), newSecret = secret->text().trimmed();
	if (newId != cfg.clientId || newSecret != cfg.clientSecret) {
		/* another app: its tokens are not ours */
		cfg.accessToken.clear();
		cfg.refreshToken.clear();
		cfg.accessExpires = 0;
	}
	cfg.clientId = newId;
	cfg.clientSecret = newSecret;
	cfg.save();
	if (login)
		Login();
	else
		Connect();
}

void ChzzkChatDock::StopLoginServer()
{
	for (QTcpServer **s : {&loginServer4, &loginServer6}) {
		if (*s) {
			(*s)->close();
			(*s)->deleteLater();
			*s = nullptr;
		}
	}
}

void ChzzkChatDock::Login()
{
	if (cfg.clientId.isEmpty() || cfg.clientSecret.isEmpty()) {
		ShowSettings();
		return;
	}
	StopLoginServer();
	loginState = QString::number(QRandomGenerator::global()->generate64(), 16);

	/* the browser comes back to http://localhost:<port>/chzzk/callback (IPv4 or IPv6) */
	loginServer4 = new QTcpServer(this);
	loginServer6 = new QTcpServer(this);
	const bool ok4 = loginServer4->listen(QHostAddress::LocalHost, RedirectPort());
	const bool ok6 = loginServer6->listen(QHostAddress::LocalHostIPv6, RedirectPort());
	if (!ok4 && !ok6) {
		StopLoginServer();
		System(T("Login.PortBusy").arg(RedirectPort()));
		return;
	}
	for (QTcpServer *s : {loginServer4, loginServer6})
		connect(s, &QTcpServer::newConnection, this, [this, s] {
			while (QTcpSocket *c = s->nextPendingConnection()) {
				connect(c, &QTcpSocket::readyRead, this, [this, c] { OnLoginRequest(c); });
				connect(c, &QTcpSocket::disconnected, c, &QObject::deleteLater);
			}
		});
	QTimer::singleShot(10 * 60 * 1000, this, [this, st = loginState] {
		if (loginState == st)
			StopLoginServer();
	});

	/* every value fully percent-encoded (the redirect URI's ':' and '/' included): the
	 * account-interlock page is a script page that shows nothing when it cannot read them */
	auto enc = [](const QString &v) { return QString::fromLatin1(QUrl::toPercentEncoding(v)); };
	QUrl u = QUrl::fromEncoded((pf.authUrl + "?clientId=" + enc(cfg.clientId.trimmed()) +
				    "&redirectUri=" + enc(RedirectUri()) + "&state=" + enc(loginState))
					   .toUtf8());
	SetState(LoggedOut, T("Status.LoginInBrowser"));
	/* a blank page means the app registration does not match (redirect URL, client ID) */
	System(T("Login.BlankHint").arg(RedirectUri()));
	const QByteArray testCmd = qgetenv("CHZZK_TEST_OPEN_CMD");
	if (!testCmd.isEmpty())
		QProcess::startDetached(QString::fromUtf8(testCmd), {u.toString(QUrl::FullyEncoded)});
	else
		QDesktopServices::openUrl(u);
}

void ChzzkChatDock::OnLoginRequest(QTcpSocket *c)
{
	const QByteArray req = c->property("req").toByteArray() + c->readAll();
	c->setProperty("req", req);
	if (!req.contains("\r\n\r\n") && req.size() < 8192)
		return;
	const QList<QByteArray> parts = req.left(req.indexOf("\r\n")).split(' ');
	const QUrl target("http://localhost" + QString::fromUtf8(parts.value(1)));
	const QUrlQuery q(target);
	const QString code = q.queryItemValue("code", QUrl::FullyDecoded);
	const QString st = q.queryItemValue("state", QUrl::FullyDecoded);
	const bool ours = target.path() == "/" + pf.id + "/callback" && !code.isEmpty() && st == loginState &&
			  !loginState.isEmpty();

	const QByteArray page = (ours ? T("Login.PageOk") : T("Login.PageBad")).toUtf8();
	QByteArray resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n"
			  "Content-Length: " +
			  QByteArray::number(page.size()) + "\r\n\r\n" + page;
	c->write(resp);
	c->disconnectFromHost();
	if (!ours)
		return;

	loginState.clear();
	StopLoginServer();
	QJsonObject b{{"grantType", "authorization_code"},
		      {"clientId", cfg.clientId},
		      {"clientSecret", cfg.clientSecret},
		      {"code", code}};
	if (pf.socketIo)
		b.insert("state", st);
	Api("POST", "/auth/v1/token", b, false, [=](int rc, const QJsonObject &c2, const QString &err) {
		if (rc != 200 || c2.value("accessToken").toString().isEmpty()) {
			System(T("Login.Failed").arg(err.isEmpty() ? QString::number(rc) : err));
			SetState(LoggedOut);
			return;
		}
		cfg.accessToken = c2.value("accessToken").toString();
		cfg.refreshToken = c2.value("refreshToken").toString();
		cfg.accessExpires = QDateTime::currentSecsSinceEpoch() + ExpiresIn(c2.value("expiresIn"));
		cfg.save();
		retryDelay = 2;
		Connect();
	});
}

void ChzzkChatDock::Logout()
{
	if (!cfg.refreshToken.isEmpty()) {
		QJsonObject b{{"clientId", cfg.clientId},
			      {"clientSecret", cfg.clientSecret},
			      {"token", cfg.refreshToken},
			      {"tokenTypeHint", "refresh_token"}};
		Api("POST", "/auth/v1/token/revoke", b, false, [](int, const QJsonObject &, const QString &) {});
	}
	generation++;
	retryTimer.stop();
	pingTimer.stop();
	cfg.accessToken.clear();
	cfg.refreshToken.clear();
	cfg.accessExpires = 0;
	cfg.save();
	SetState(LoggedOut);
	ws.close();
}

/* ---------------------------------------------------------------------------------------- */
/* module                                                                                   */

static QList<QPointer<ChzzkChatDock>> g_docks;

static void AddChatDock(QMainWindow *main, const ChatPlatform &pf)
{
	auto *dock = new ChzzkChatDock(pf, main);
	const QByteArray id = (pf.id + "-chat-dock").toUtf8();
	if (!obs_frontend_add_dock_by_id(id.constData(), dock->Tr("Title").toUtf8().constData(), dock)) {
		delete dock;
		return;
	}
	g_docks.append(dock);
}

bool obs_module_load(void)
{
	auto *main = static_cast<QMainWindow *>(obs_frontend_get_main_window());
	if (!main)
		return false;
	AddChatDock(main, Chzzk());
	AddChatDock(main, Cime());
	obs_frontend_add_event_callback(
		[](enum obs_frontend_event event, void *) {
			for (auto &d : g_docks) {
				if (!d)
					continue;
				if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
					if (qEnvironmentVariableIsSet("CHZZK_TEST_SHOW")) /* tests: screenshot */
						if (auto *dw = qobject_cast<QWidget *>(d->parentWidget())) {
							dw->setVisible(true);
							dw->resize(420, 640);
						}
					if (qEnvironmentVariableIsSet(
						    "CHZZK_TEST_GRAB")) /* tests: picture of the dock */
						QTimer::singleShot(
							qEnvironmentVariableIntValue("CHZZK_TEST_GRAB") * 1000, d,
							[w = d.data()] {
								w->grab().save(
									QString("/tmp/claude-0/obstest/dock-%1.png")
										.arg(w->Tr("Title")));
							});
					d->Start();
				} else if (event == OBS_FRONTEND_EVENT_EXIT) {
					d->Stop();
				}
			}
		},
		nullptr);
	return true;
}

void obs_module_unload(void)
{
	g_docks.clear(); /* owned by the main window */
}
