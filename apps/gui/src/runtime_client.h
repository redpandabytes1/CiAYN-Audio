// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// RuntimeClient - one connection to ciayn-audio's runtime control socket
// (protocol v1, Milestone 16). Asynchronous, on the GUI thread:
// QLocalSocket (AF_UNIX stream; an absolute name is used as the socket
// path), newline-delimited JSON, one request id per request, responses in
// FIFO order (checked by id), a timeout per request, a `hello` handshake
// and automatic reconnection with backoff.
//
// Every accepted request gets exactly one callback: the engine's response,
// or a transport failure (connection lost, protocol error, timeout). After
// a transport failure the caller cannot know whether the engine received
// the request - RuntimeClient never resends anything.

#include "line_framer.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QList>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <QTimer>

#include <deque>
#include <functional>

namespace ciayn::gui {

struct RuntimeResponse {
    bool ok{false};
    QJsonObject result;          // ok: the "result" object
    QString code;                // !ok: error code, or "transport" for a transport failure
    QString message;
    QStringList params;          // error.params, when present
    bool transportFailure{false};
};

class RuntimeClient final : public QObject {
    Q_OBJECT

public:
    enum class State { Disconnected, Connecting, Handshaking, Ready, Unsupported };
    Q_ENUM(State)

    struct Options {
        QString name{QStringLiteral("client")};   // for logs
        int requestTimeoutMs{3000};
        QList<int> backoffMs{250, 500, 1000, 2000, 5000};
        bool autoReconnect{true};
    };

    using Callback = std::function<void(const RuntimeResponse&)>;

    explicit RuntimeClient(Options options, QObject* parent = nullptr);
    explicit RuntimeClient(QObject* parent = nullptr) : RuntimeClient(Options{}, parent) {}
    ~RuntimeClient() override;

    // The socket path to use; empty disconnects and stops reconnecting.
    // A different path reconnects.
    void setPath(const QString& path);
    [[nodiscard]] QString path() const { return path_; }

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool ready() const noexcept { return state_ == State::Ready; }
    // The handshake's hello result and its instance_id ("" if absent).
    [[nodiscard]] QJsonObject hello() const { return hello_; }
    [[nodiscard]] QString instanceId() const;
    [[nodiscard]] QString lastError() const { return lastError_; }

    // Sends a request (only while Ready). Returns the request id, or 0 if
    // nothing was sent (not ready / write failed) - then the callback is
    // never called.
    quint64 request(const QString& cmd, const QJsonObject& args, Callback callback);

    [[nodiscard]] int outstanding() const noexcept { return static_cast<int>(pending_.size()); }

    // Drops the connection now (failing outstanding requests) and
    // reconnects with backoff (tests, and after an instance mismatch).
    void reconnect(const QString& reason);

    // Test access.
    struct Sent {
        quint64 id;
        QString cmd;
        QJsonObject args;
    };
    [[nodiscard]] const QList<Sent>& sentLog() const { return sent_; }
    void clearSentLog() { sent_.clear(); }

signals:
    void stateChanged();
    void becameReady();
    // The connection ended (reason: text). hadOutstanding: requests were
    // failed with a transport failure.
    void connectionLost(const QString& reason, bool hadOutstanding);

private:
    struct Pending {
        quint64 id;
        Callback callback;
        QElapsedTimer started;
        bool handshake{false};
    };

    void connectNow();
    void setState(State s);
    void onConnected();
    void onReadyRead();
    void onDisconnected();
    void onError(QLocalSocket::LocalSocketError error);
    void onTimeoutCheck();
    void drop(const QString& reason, bool scheduleReconnect);
    void handleLine(const QByteArray& line);
    quint64 send(const QString& cmd, const QJsonObject& args, Callback callback, bool handshake);

    Options options_;
    QLocalSocket* socket_{nullptr};
    LineFramer framer_;
    QString path_;
    State state_{State::Disconnected};
    QJsonObject hello_;
    QString lastError_;
    std::deque<Pending> pending_;
    quint64 nextId_{1};
    int attempt_{0};
    QTimer reconnectTimer_;
    QTimer timeoutTimer_;
    QList<Sent> sent_;
    bool dropping_{false};
};

} // namespace ciayn::gui
