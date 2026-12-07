// SPDX-License-Identifier: GPL-3.0-or-later
#include "runtime_client.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>

namespace ciayn::gui {

namespace {

constexpr int kProtocolVersion = 1;
constexpr qint64 kMaxBufferedWrite = 64 * 1024;

} // namespace

RuntimeClient::RuntimeClient(Options options, QObject* parent)
    : QObject(parent)
    , options_(std::move(options))
    , socket_(new QLocalSocket(this))
{
    connect(socket_, &QLocalSocket::connected, this, &RuntimeClient::onConnected);
    connect(socket_, &QLocalSocket::readyRead, this, &RuntimeClient::onReadyRead);
    connect(socket_, &QLocalSocket::disconnected, this, &RuntimeClient::onDisconnected);
    connect(socket_, &QLocalSocket::errorOccurred, this, &RuntimeClient::onError);
    reconnectTimer_.setSingleShot(true);
    connect(&reconnectTimer_, &QTimer::timeout, this, &RuntimeClient::connectNow);
    timeoutTimer_.setInterval(100);
    connect(&timeoutTimer_, &QTimer::timeout, this, &RuntimeClient::onTimeoutCheck);
}

RuntimeClient::~RuntimeClient()
{
    // No callbacks into a half-destroyed owner.
    pending_.clear();
    socket_->disconnect(this);
    socket_->abort();
}

QString RuntimeClient::instanceId() const
{
    return hello_.value(QStringLiteral("instance_id")).toString();
}

void RuntimeClient::setState(State s)
{
    if (s == state_)
        return;
    state_ = s;
    emit stateChanged();
}

void RuntimeClient::setPath(const QString& path)
{
    if (path == path_)
        return;
    path_ = path;
    attempt_ = 0;
    reconnectTimer_.stop();
    if (state_ == State::Unsupported)
        setState(State::Disconnected);
    drop(QStringLiteral("socket path changed"), false);
    if (!path_.isEmpty())
        connectNow();
}

void RuntimeClient::connectNow()
{
    if (path_.isEmpty() || state_ == State::Unsupported)
        return;
    framer_.clear();
    socket_->abort();
    setState(State::Connecting);
    socket_->connectToServer(path_);
}

void RuntimeClient::onConnected()
{
    setState(State::Handshaking);
    send(QStringLiteral("hello"), {}, [this](const RuntimeResponse& r) {
        if (r.transportFailure)
            return;   // drop() already handled it
        const int protocol = r.result.value(QStringLiteral("protocol")).toInt(-1);
        if (r.ok && protocol == kProtocolVersion) {
            hello_ = r.result;
            attempt_ = 0;
            lastError_.clear();
            setState(State::Ready);
            emit becameReady();
            return;
        }
        lastError_ = r.ok ? tr("unsupported engine protocol %1 (this GUI speaks protocol %2)")
                                .arg(protocol).arg(kProtocolVersion)
                          : tr("handshake refused: [%1] %2").arg(r.code, r.message);
        // No retry loop against an engine that cannot be used.
        drop(lastError_, false);
        setState(State::Unsupported);
    }, true);
}

quint64 RuntimeClient::request(const QString& cmd, const QJsonObject& args, Callback callback)
{
    if (state_ != State::Ready)
        return 0;
    return send(cmd, args, std::move(callback), false);
}

quint64 RuntimeClient::send(const QString& cmd, const QJsonObject& args, Callback callback, bool handshake)
{
    QJsonObject req = args;
    const quint64 id = nextId_++;
    req.insert(QStringLiteral("v"), kProtocolVersion);
    req.insert(QStringLiteral("id"), static_cast<qint64>(id));
    req.insert(QStringLiteral("cmd"), cmd);
    QByteArray line = QJsonDocument(req).toJson(QJsonDocument::Compact);
    line.append('\n');
    if (socket_->write(line) != line.size()) {
        drop(tr("write failed: %1").arg(socket_->errorString()), true);
        return 0;
    }
    // From here the request counts as sent: a later loss is a transport
    // failure (outcome unknown), never "not sent".
    Pending p{id, std::move(callback), {}, handshake};
    p.started.start();
    pending_.push_back(std::move(p));
    sent_.append(Sent{id, cmd, args});
    if (!timeoutTimer_.isActive())
        timeoutTimer_.start();
    if (socket_->bytesToWrite() > kMaxBufferedWrite)
        drop(tr("the engine is not reading (output buffer full)"), true);
    return id;
}

void RuntimeClient::onReadyRead()
{
    if (!framer_.append(socket_->readAll())) {
        drop(tr("protocol error: response line too long"), true);
        return;
    }
    QByteArray line;
    while (state_ == State::Handshaking || state_ == State::Ready) {
        if (!framer_.takeLine(line))
            break;
        handleLine(line);
    }
}

void RuntimeClient::handleLine(const QByteArray& line)
{
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        drop(tr("protocol error: invalid JSON from the engine"), true);
        return;
    }
    const QJsonObject o = doc.object();
    if (pending_.empty()) {
        drop(tr("protocol error: unsolicited response"), true);
        return;
    }
    const QJsonValue idv = o.value(QStringLiteral("id"));
    if (o.value(QStringLiteral("v")).toInt(-1) != kProtocolVersion || !idv.isDouble()
        || static_cast<quint64>(idv.toInteger(-1)) != pending_.front().id) {
        drop(tr("protocol error: response does not match the request (id)"), true);
        return;
    }
    Pending p = std::move(pending_.front());
    pending_.pop_front();
    if (pending_.empty())
        timeoutTimer_.stop();
    RuntimeResponse r;
    r.ok = o.value(QStringLiteral("ok")).toBool(false);
    if (r.ok) {
        r.result = o.value(QStringLiteral("result")).toObject();
    } else {
        const QJsonObject e = o.value(QStringLiteral("error")).toObject();
        r.code = e.value(QStringLiteral("code")).toString();
        r.message = e.value(QStringLiteral("message")).toString();
        for (const QJsonValue& v : e.value(QStringLiteral("params")).toArray())
            r.params << v.toString();
    }
    if (p.callback)
        p.callback(r);
}

void RuntimeClient::onTimeoutCheck()
{
    if (pending_.empty()) {
        timeoutTimer_.stop();
        return;
    }
    if (pending_.front().started.elapsed() > options_.requestTimeoutMs)
        drop(tr("no response from the engine within %1 ms").arg(options_.requestTimeoutMs), true);
}

void RuntimeClient::onDisconnected()
{
    drop(tr("connection closed by the engine"), true);
}

void RuntimeClient::onError(QLocalSocket::LocalSocketError error)
{
    if (error == QLocalSocket::PeerClosedError && state_ != State::Connecting)
        return;   // disconnected() follows
    drop(socket_->errorString(), true);
}

void RuntimeClient::reconnect(const QString& reason)
{
    drop(reason, true);
}

void RuntimeClient::drop(const QString& reason, bool scheduleReconnect)
{
    if (dropping_)
        return;
    if (state_ == State::Disconnected && pending_.empty() && socket_->state() == QLocalSocket::UnconnectedState) {
        // Already down (e.g. a refused connect reported twice): only make
        // sure a reconnect is scheduled.
        if (scheduleReconnect && options_.autoReconnect && !path_.isEmpty() && !reconnectTimer_.isActive()) {
            const int i = std::min(attempt_, static_cast<int>(options_.backoffMs.size()) - 1);
            ++attempt_;
            reconnectTimer_.start(options_.backoffMs.value(i, 5000));
        }
        return;
    }
    dropping_ = true;
    lastError_ = reason;
    std::deque<Pending> failed;
    failed.swap(pending_);
    timeoutTimer_.stop();
    framer_.clear();
    socket_->abort();
    if (state_ != State::Unsupported)
        setState(State::Disconnected);
    bool hadOutstanding = false;
    for (Pending& p : failed) {
        if (p.handshake)
            continue;
        hadOutstanding = true;
        RuntimeResponse r;
        r.transportFailure = true;
        r.code = QStringLiteral("transport");
        r.message = reason;
        if (p.callback)
            p.callback(r);
    }
    dropping_ = false;
    emit connectionLost(reason, hadOutstanding);
    if (scheduleReconnect && options_.autoReconnect && !path_.isEmpty() && state_ != State::Unsupported) {
        const int i = std::min(attempt_, static_cast<int>(options_.backoffMs.size()) - 1);
        ++attempt_;
        reconnectTimer_.start(options_.backoffMs.value(i, 5000));
    }
}

} // namespace ciayn::gui
