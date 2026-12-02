/******************************************************************************
    StudioPulse CHZZK chat: a small WebSocket client (RFC 6455).

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#include "websocket-client.hpp"

#include <QCryptographicHash>
#include <QRandomGenerator>

static const char *kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
static constexpr qint64 kMaxMessage = 4 * 1024 * 1024; /* sanity limit for one message */

WebSocketClient::WebSocketClient(QObject *parent) : QObject(parent)
{
	handshakeTimer.setSingleShot(true);
	connect(&handshakeTimer, &QTimer::timeout, this, [this] { fail("timeout"); });
}

WebSocketClient::~WebSocketClient()
{
	if (socket) {
		socket->disconnect(this);
		socket->abort();
	}
}

void WebSocketClient::open(const QUrl &u)
{
	if (socket) {
		socket->disconnect(this);
		socket->abort();
		socket->deleteLater();
	}
	url = u;
	buffer.clear();
	fragment.clear();
	closedSignalled = false;
	socket = new QSslSocket(this);
	connect(socket, &QSslSocket::disconnected, this, &WebSocketClient::onDisconnected);
	connect(socket, &QSslSocket::readyRead, this, &WebSocketClient::onReadyRead);
	connect(socket, &QAbstractSocket::errorOccurred, this,
		[this](QAbstractSocket::SocketError) { fail(socket ? socket->errorString() : QString("error")); });
	state = Connecting;
	handshakeTimer.start(10000);
	const bool tls = url.scheme() == "wss" || url.scheme() == "https";
	const quint16 port = (quint16)url.port(tls ? 443 : 80);
	if (tls) {
		connect(socket, &QSslSocket::encrypted, this, &WebSocketClient::onConnected);
		socket->connectToHostEncrypted(url.host(), port);
	} else {
		connect(socket, &QSslSocket::connected, this, &WebSocketClient::onConnected);
		socket->connectToHost(url.host(), port);
	}
}

void WebSocketClient::onConnected()
{
	state = Handshake;
	QByteArray raw(16, 0);
	for (char &c : raw)
		c = (char)QRandomGenerator::global()->bounded(256);
	key = raw.toBase64();

	QByteArray path = url.path(QUrl::FullyEncoded).toUtf8();
	if (path.isEmpty())
		path = "/";
	if (url.hasQuery())
		path += "?" + url.query(QUrl::FullyEncoded).toUtf8();
	const bool tls = url.scheme() == "wss" || url.scheme() == "https";
	QByteArray host = url.host().toUtf8();
	if (url.port() != -1 && url.port() != (tls ? 443 : 80))
		host += ":" + QByteArray::number(url.port());

	QByteArray req;
	req += "GET " + path + " HTTP/1.1\r\n";
	req += "Host: " + host + "\r\n";
	req += "Upgrade: websocket\r\n";
	req += "Connection: Upgrade\r\n";
	req += "Sec-WebSocket-Key: " + key + "\r\n";
	req += "Sec-WebSocket-Version: 13\r\n";
	req += "Origin: " + QByteArray(tls ? "https://" : "http://") + url.host().toUtf8() + "\r\n";
	req += "User-Agent: StudioPulse\r\n\r\n";
	socket->write(req);
}

void WebSocketClient::onReadyRead()
{
	buffer += socket->readAll();
	if (state == Handshake) {
		const int end = buffer.indexOf("\r\n\r\n");
		if (end < 0) {
			if (buffer.size() > 16384)
				fail("bad handshake");
			return;
		}
		const QByteArray head = buffer.left(end);
		buffer.remove(0, end + 4);
		const QList<QByteArray> lines = head.split('\n');
		if (lines.isEmpty() || !lines[0].contains(" 101")) {
			fail("handshake refused: " + QString::fromUtf8(lines.value(0).trimmed()));
			return;
		}
		const QByteArray expect = QCryptographicHash::hash(key + kGuid, QCryptographicHash::Sha1).toBase64();
		bool ok = false;
		for (const QByteArray &l : lines) {
			const int colon = l.indexOf(':');
			if (colon > 0 && l.left(colon).trimmed().toLower() == "sec-websocket-accept")
				ok = l.mid(colon + 1).trimmed() == expect;
		}
		if (!ok) {
			fail("handshake: wrong accept key");
			return;
		}
		handshakeTimer.stop();
		state = Open;
		emit opened();
	}
	if (state == Open || state == Closing)
		parseFrames();
}

void WebSocketClient::parseFrames()
{
	for (;;) {
		if (buffer.size() < 2)
			return;
		const auto *b = reinterpret_cast<const uchar *>(buffer.constData());
		const bool fin = b[0] & 0x80;
		const int opcode = b[0] & 0x0F;
		const bool masked = b[1] & 0x80;
		qint64 len = b[1] & 0x7F;
		int pos = 2;
		if (len == 126) {
			if (buffer.size() < 4)
				return;
			len = (qint64(b[2]) << 8) | b[3];
			pos = 4;
		} else if (len == 127) {
			if (buffer.size() < 10)
				return;
			len = 0;
			for (int i = 0; i < 8; i++)
				len = (len << 8) | b[2 + i];
			pos = 10;
		}
		if (len < 0 || len > kMaxMessage) {
			fail("message too large");
			return;
		}
		uchar mask[4] = {0, 0, 0, 0};
		if (masked) {
			if (buffer.size() < pos + 4)
				return;
			memcpy(mask, b + pos, 4);
			pos += 4;
		}
		if (buffer.size() < pos + len)
			return;
		QByteArray payload = buffer.mid(pos, (int)len);
		buffer.remove(0, pos + (int)len);
		if (masked)
			for (int i = 0; i < payload.size(); i++)
				payload[i] = (char)(payload[i] ^ mask[i % 4]);

		switch (opcode) {
		case 0x0: /* continuation */
			fragment += payload;
			if (fragment.size() > kMaxMessage) {
				fail("message too large");
				return;
			}
			if (fin) {
				if (fragmentOpcode == 0x1)
					emit textMessage(QString::fromUtf8(fragment));
				fragment.clear();
			}
			break;
		case 0x1: /* text */
		case 0x2: /* binary (ignored) */
			if (fin) {
				if (opcode == 0x1)
					emit textMessage(QString::fromUtf8(payload));
			} else {
				fragment = payload;
				fragmentOpcode = opcode;
			}
			break;
		case 0x8: /* close */
			if (state == Open)
				sendFrame(0x8, payload.left(2));
			state = Closing;
			socket->disconnectFromHost();
			return;
		case 0x9: /* ping */
			sendFrame(0xA, payload);
			break;
		default: /* pong, reserved */
			break;
		}
		if (!socket)
			return; /* closed from a slot */
	}
}

void WebSocketClient::sendFrame(int opcode, const QByteArray &payload)
{
	if (!socket)
		return;
	QByteArray f;
	f.append((char)(0x80 | opcode));
	const qint64 n = payload.size();
	if (n < 126) {
		f.append((char)(0x80 | n));
	} else if (n < 65536) {
		f.append((char)(0x80 | 126));
		f.append((char)((n >> 8) & 0xFF));
		f.append((char)(n & 0xFF));
	} else {
		f.append((char)(0x80 | 127));
		for (int i = 7; i >= 0; i--)
			f.append((char)((n >> (8 * i)) & 0xFF));
	}
	uchar mask[4];
	for (uchar &m : mask)
		m = (uchar)QRandomGenerator::global()->bounded(256);
	f.append(reinterpret_cast<const char *>(mask), 4);
	QByteArray body = payload;
	for (int i = 0; i < body.size(); i++)
		body[i] = (char)(body[i] ^ mask[i % 4]);
	f += body;
	socket->write(f);
}

void WebSocketClient::sendText(const QString &text)
{
	if (state == Open)
		sendFrame(0x1, text.toUtf8());
}

void WebSocketClient::close()
{
	handshakeTimer.stop();
	if (!socket)
		return;
	if (state == Open) {
		state = Closing;
		sendFrame(0x8, QByteArray("\x03\xe8", 2)); /* 1000 normal */
		socket->disconnectFromHost();
	} else {
		fail("closed");
	}
}

void WebSocketClient::onDisconnected()
{
	fail(state == Closing ? QString("closed") : QString("connection lost"));
}

void WebSocketClient::fail(const QString &reason)
{
	handshakeTimer.stop();
	const bool was = state != Idle;
	state = Idle;
	if (socket) {
		QSslSocket *s = socket;
		socket = nullptr;
		s->disconnect(this);
		s->abort();
		s->deleteLater();
	}
	if (was && !closedSignalled) {
		closedSignalled = true;
		emit closed(reason);
	}
}
