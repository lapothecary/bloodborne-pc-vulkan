// SPDX-License-Identifier: GPL-2.0-or-later
// Lightweight Qt6::Network HTTP/1.1 fallback for Qt6::HttpServer.
#include <QHttpServer>

#include <QTimer>

namespace {

const char* StatusPhrase(QHttpServerResponder::StatusCode code) {
    using S = QHttpServerResponder::StatusCode;
    switch (code) {
    case S::Continue: return "Continue";
    case S::Ok: return "OK";
    case S::Created: return "Created";
    case S::Accepted: return "Accepted";
    case S::NoContent: return "No Content";
    case S::MovedPermanently: return "Moved Permanently";
    case S::Found: return "Found";
    case S::NotModified: return "Not Modified";
    case S::BadRequest: return "Bad Request";
    case S::Unauthorized: return "Unauthorized";
    case S::Forbidden: return "Forbidden";
    case S::NotFound: return "Not Found";
    case S::MethodNotAllowed: return "Method Not Allowed";
    case S::Conflict: return "Conflict";
    case S::PayloadTooLarge: return "Payload Too Large";
    case S::UnsupportedMediaType: return "Unsupported Media Type";
    case S::TooManyRequests: return "Too Many Requests";
    case S::InternalServerError: return "Internal Server Error";
    case S::NotImplemented: return "Not Implemented";
    case S::BadGateway: return "Bad Gateway";
    case S::ServiceUnavailable: return "Service Unavailable";
    }
    return "OK";
}

QHttpServerRequest::Method ParseMethod(const QByteArray& token) {
    using M = QHttpServerRequest::Method;
    if (token == "GET") return M::Get;
    if (token == "POST") return M::Post;
    if (token == "PUT") return M::Put;
    if (token == "DELETE") return M::Delete;
    if (token == "HEAD") return M::Head;
    if (token == "OPTIONS") return M::Options;
    if (token == "PATCH") return M::Patch;
    if (token == "CONNECT") return M::Connect;
    if (token == "TRACE") return M::Trace;
    return M::Unknown;
}

// Decodes HTTP/1.1 Transfer-Encoding: chunked body; returns 1 on complete, 0 on incomplete, -1 on error.
int TryDecodeChunked(const QByteArray& raw, int bodyStart, QByteArray& outBody, int& consumedEnd) {
    outBody.clear();
    int pos = bodyStart;
    while (true) {
        const int crlf = raw.indexOf("\r\n", pos);
        if (crlf < 0) return 0;
        QByteArray sizeLine = raw.mid(pos, crlf - pos);
        const int semi = sizeLine.indexOf(';');
        if (semi >= 0) sizeLine.truncate(semi);
        bool ok = false;
        const int chunkLen = sizeLine.trimmed().toInt(&ok, 16);
        if (!ok || chunkLen < 0 || chunkLen > 32 * 1024 * 1024) return -1;
        pos = crlf + 2;
        if (chunkLen == 0) {
            const int endTrailers = raw.indexOf("\r\n", pos);
            if (endTrailers < 0) return 0;
            consumedEnd = endTrailers + 2;
            return 1;
        }
        if (raw.size() < pos + chunkLen + 2) return 0;
        outBody.append(raw.constData() + pos, chunkLen);
        pos += chunkLen + 2;
    }
}

struct ConnBuffer : public QObject {
    QByteArray buf;
    bool closed = false;
    explicit ConnBuffer(QObject* parent) : QObject(parent) {}
};

} // namespace

void QHttpServerResponder::sendResponse(const QHttpServerResponse& response) {
    if (m_sent || !m_socket || m_socket->state() != QAbstractSocket::ConnectedState) {
        return;
    }
    m_sent = true;
    const int code = static_cast<int>(response.statusCode());
    QByteArray wire;
    wire.reserve(256 + response.data().size());
    wire.append("HTTP/1.1 ");
    wire.append(QByteArray::number(code));
    wire.append(' ');
    wire.append(StatusPhrase(response.statusCode()));
    wire.append("\r\n");

    const QHttpHeaders hdrs = response.headers();
    bool hasContentLength = false;
    bool hasConnection = false;
    for (qsizetype i = 0; i < hdrs.size(); ++i) {
        const auto nameView = hdrs.nameAt(i);
        const auto valView = hdrs.valueAt(i);
        const QByteArray name(nameView.data(), nameView.size());
        const QByteArray val(valView.data(), valView.size());
        if (name.compare("content-length", Qt::CaseInsensitive) == 0) {
            hasContentLength = true;
        } else if (name.compare("connection", Qt::CaseInsensitive) == 0) {
            hasConnection = true;
        }
        wire.append(name);
        wire.append(": ");
        wire.append(val);
        wire.append("\r\n");
    }
    if (!hasContentLength) {
        wire.append("Content-Length: ");
        wire.append(QByteArray::number(response.data().size()));
        wire.append("\r\n");
    }
    if (!hasConnection) {
        wire.append("Connection: close\r\n");
    }
    wire.append("\r\n");
    if (!m_headOnly && !response.data().isEmpty()) {
        wire.append(response.data());
    }
    m_socket->write(wire);
    m_socket->flush();
    m_socket->disconnectFromHost();
}

QRegularExpression QHttpServer::compileRule(const QString& rule, int& argCountOut) {
    argCountOut = 0;
    QString pattern = QStringLiteral("^");
    const QString marker = QStringLiteral("<arg>");
    qsizetype pos = 0;
    while (pos < rule.size()) {
        const qsizetype next = rule.indexOf(marker, pos);
        if (next < 0) {
            pattern += QRegularExpression::escape(rule.mid(pos));
            break;
        }
        if (next > pos) {
            pattern += QRegularExpression::escape(rule.mid(pos, next - pos));
        }
        pattern += QStringLiteral("([^/]+)");
        ++argCountOut;
        pos = next + marker.size();
    }
    pattern += QStringLiteral("$");
    return QRegularExpression(pattern);
}

bool QHttpServer::bind(QTcpServer* server) {
    if (!server) return false;
    QObject::connect(server, &QTcpServer::newConnection, this, [this, server]() {
        while (server->hasPendingConnections()) {
            if (QTcpSocket* sock = server->nextPendingConnection()) {
                handleConnection(sock);
            }
        }
    });
    return true;
}

void QHttpServer::handleConnection(QTcpSocket* socket) {
    auto* state = new ConnBuffer(socket);
    QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);

    // Guard idle connections so leaked sockets cannot pile up.
    auto* timeout = new QTimer(socket);
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, socket, &QTcpSocket::abort);
    timeout->start(15000);

    QObject::connect(socket, &QTcpSocket::readyRead, this, [this, socket, state, timeout]() {
        if (state->closed) return;
        state->buf.append(socket->readAll());
        constexpr qsizetype kMaxRequestBytes = 16 * 1024 * 1024;
        if (state->buf.size() > kMaxRequestBytes) {
            state->closed = true;
            QHttpServerResponder resp(socket);
            resp.sendResponse(QHttpServerResponse(QHttpServerResponder::StatusCode::PayloadTooLarge));
            return;
        }
        const int hdrEnd = state->buf.indexOf("\r\n\r\n");
        if (hdrEnd < 0) return;

        const QByteArray head = state->buf.left(hdrEnd);
        const QList<QByteArray> lines = head.split('\n');
        if (lines.isEmpty()) {
            state->closed = true;
            socket->abort();
            return;
        }
        QByteArray reqLine = lines[0];
        if (reqLine.endsWith('\r')) reqLine.chop(1);
        const QList<QByteArray> parts = reqLine.split(' ');
        if (parts.size() < 2) {
            state->closed = true;
            QHttpServerResponder resp(socket);
            resp.sendResponse(QHttpServerResponse(QHttpServerResponder::StatusCode::BadRequest));
            return;
        }

        QHttpServerRequest req;
        req.m_method = ParseMethod(parts[0].trimmed());
        req.m_remoteAddress = socket->peerAddress();
        req.m_remotePort = socket->peerPort();
        req.m_localAddress = socket->localAddress();
        req.m_localPort = socket->localPort();

        qsizetype contentLen = 0;
        bool isChunked = false;
        QByteArray hostHdr;
        for (int i = 1; i < lines.size(); ++i) {
            QByteArray line = lines[i];
            if (line.endsWith('\r')) line.chop(1);
            const int colon = line.indexOf(':');
            if (colon <= 0) continue;
            const QByteArray k = line.left(colon).trimmed();
            const QByteArray v = line.mid(colon + 1).trimmed();
            req.m_headers.append(k, v);
            if (k.compare("content-length", Qt::CaseInsensitive) == 0) {
                contentLen = v.toLongLong();
            } else if (k.compare("transfer-encoding", Qt::CaseInsensitive) == 0 &&
                       v.toLower().contains("chunked")) {
                isChunked = true;
            } else if (k.compare("host", Qt::CaseInsensitive) == 0) {
                hostHdr = v;
            }
        }

        const int bodyStart = hdrEnd + 4;
        if (isChunked) {
            int consumed = 0;
            const int rc = TryDecodeChunked(state->buf, bodyStart, req.m_body, consumed);
            if (rc == 0) return;
            if (rc < 0) {
                state->closed = true;
                QHttpServerResponder resp(socket);
                resp.sendResponse(QHttpServerResponse(QHttpServerResponder::StatusCode::BadRequest));
                return;
            }
        } else {
            if (contentLen < 0 || contentLen > kMaxRequestBytes) {
                state->closed = true;
                QHttpServerResponder resp(socket);
                resp.sendResponse(
                    QHttpServerResponse(QHttpServerResponder::StatusCode::PayloadTooLarge));
                return;
            }
            if (state->buf.size() < bodyStart + contentLen) return;
            req.m_body = state->buf.mid(bodyStart, contentLen);
        }

        const QString rawTarget = QString::fromUtf8(parts[1].trimmed());
        if (rawTarget.startsWith(QStringLiteral("http://")) ||
            rawTarget.startsWith(QStringLiteral("https://"))) {
            req.m_url = QUrl(rawTarget);
        } else {
            const QString host =
                hostHdr.isEmpty() ? QStringLiteral("127.0.0.1") : QString::fromUtf8(hostHdr);
            const QString path = rawTarget.startsWith('/') ? rawTarget : (QStringLiteral("/") + rawTarget);
            req.m_url = QUrl(QStringLiteral("http://") + host + path);
        }

        state->closed = true;
        timeout->stop();
        QHttpServerResponder responder(socket, req.m_method == QHttpServerRequest::Method::Head);
        dispatchRequest(req, responder);
    });
}

void QHttpServer::dispatchRequest(const QHttpServerRequest& req, QHttpServerResponder& resp) {
    const QString path = req.url().path(QUrl::FullyEncoded);
    for (const auto& r : m_routes) {
        if (!(r.methods & req.method())) continue;
        const QRegularExpressionMatch m = r.regex.match(path);
        if (!m.hasMatch()) continue;
        QStringList args;
        args.reserve(r.argCount);
        for (int i = 1; i <= r.argCount; ++i) {
            args.append(QUrl::fromPercentEncoding(m.captured(i).toUtf8()));
        }
        r.invoke(args, req, resp);
        return;
    }
    if (m_missingHandler) {
        m_missingHandler(req, resp);
        return;
    }
    resp.sendResponse(QHttpServerResponse(QHttpServerResponder::StatusCode::NotFound));
}
