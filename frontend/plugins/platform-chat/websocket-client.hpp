/******************************************************************************
    StudioPulse CHZZK chat: a small WebSocket client (RFC 6455) on QSslSocket,
    so no Qt WebSockets module is needed.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <QByteArray>
#include <QObject>
#include <QSslSocket>
#include <QTimer>
#include <QUrl>

class WebSocketClient : public QObject {
	Q_OBJECT

public:
	explicit WebSocketClient(QObject *parent = nullptr);
	~WebSocketClient() override;

	/* ws:// or wss:// */
	void open(const QUrl &url);
	void close();
	bool isOpen() const { return state == Open; }
	void sendText(const QString &text);

signals:
	void opened();
	void textMessage(const QString &text);
	void closed(const QString &reason);

private:
	enum State { Idle, Connecting, Handshake, Open, Closing };

	QSslSocket *socket = nullptr;
	State state = Idle;
	QUrl url;
	QByteArray key;
	QByteArray buffer;   /* received, not yet parsed */
	QByteArray fragment; /* a message arriving in several frames */
	int fragmentOpcode = 0;
	QTimer handshakeTimer;
	bool closedSignalled = false;

	void onConnected();
	void onReadyRead();
	void onDisconnected();
	void parseFrames();
	void sendFrame(int opcode, const QByteArray &payload);
	void fail(const QString &reason);
};
