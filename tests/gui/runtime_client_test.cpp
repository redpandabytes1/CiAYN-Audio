// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime control client (Milestone 16): newline-delimited JSON framing,
// metadata validation, and RuntimeClient (QLocalSocket) against a scripted
// fake server and the real ciayn-control-sim: handshake, partial and merged
// reads, oversize lines, invalid JSON, id mismatch, timeout, disconnect with
// outstanding requests, reconnection, unsupported protocol, idle drop.

#include "line_framer.h"
#include "param_validation.h"
#include "runtime_client.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <functional>
#include <limits>
#include <memory>

#ifndef CIAYN_CONTROL_SIM
#define CIAYN_CONTROL_SIM ""
#endif

using namespace ciayn::gui;

namespace {

// A scripted protocol server. The handler gets each request and may answer
// (or not) through the socket.
class FakeServer : public QObject {
public:
    using Handler = std::function<void(QLocalSocket*, const QJsonObject&)>;

    explicit FakeServer(const QString& path) : path_(path)
    {
        QLocalServer::removeServer(path_);
        QObject::connect(&server_, &QLocalServer::newConnection, this, [this] {
            while (QLocalSocket* s = server_.nextPendingConnection()) {
                ++connections;
                sockets.append(s);
                QObject::connect(s, &QLocalSocket::readyRead, this, [this, s] {
                    buffers[s].append(s->readAll());
                    qsizetype nl;
                    while ((nl = buffers[s].indexOf('\n')) >= 0) {
                        const QByteArray line = buffers[s].left(nl);
                        buffers[s].remove(0, nl + 1);
                        const QJsonObject req = QJsonDocument::fromJson(line).object();
                        requests.append(req);
                        handler(s, req);
                    }
                });
            }
        });
        handler = [](QLocalSocket* s, const QJsonObject& req) { answer(s, req, okResult(req)); };
    }

    bool listen() { return server_.listen(path_); }
    void close()
    {
        server_.close();
        for (QLocalSocket* s : sockets)
            s->abort();
        sockets.clear();
    }

    static QJsonObject okResult(const QJsonObject& req)
    {
        QJsonObject r;
        if (req.value(QStringLiteral("cmd")).toString() == QStringLiteral("hello")) {
            r.insert(QStringLiteral("protocol"), 1);
            r.insert(QStringLiteral("instance_id"), QString(32, QLatin1Char('f')));
        }
        return r;
    }

    static QByteArray line(const QJsonObject& req, const QJsonObject& result)
    {
        QJsonObject o{{QStringLiteral("v"), 1}, {QStringLiteral("id"), req.value(QStringLiteral("id"))},
                      {QStringLiteral("ok"), true}, {QStringLiteral("result"), result}};
        return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    }

    static void answer(QLocalSocket* s, const QJsonObject& req, const QJsonObject& result)
    {
        s->write(line(req, result));
        s->flush();
    }

    QString path_;
    QLocalServer server_;
    QList<QLocalSocket*> sockets;
    QHash<QLocalSocket*, QByteArray> buffers;
    QList<QJsonObject> requests;
    int connections{0};
    Handler handler;
};

// The real simulator on a socket in a private 0700 directory.
class Sim {
public:
    explicit Sim(const QString& socket) : socket_(socket) {}
    ~Sim() { stop(); }
    bool start()
    {
        proc_.setProgram(QStringLiteral(CIAYN_CONTROL_SIM));
        proc_.setArguments({QStringLiteral("--socket"), socket_});
        proc_.start();
        if (!proc_.waitForStarted(5000))
            return false;
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < 5000) {
            proc_.waitForReadyRead(100);
            if (proc_.readAllStandardOutput().contains("READY"))
                return true;
        }
        return false;
    }
    void stop()
    {
        if (proc_.state() != QProcess::NotRunning) {
            proc_.terminate();
            if (!proc_.waitForFinished(5000))
                proc_.kill();
            proc_.waitForFinished(2000);
        }
    }

private:
    QString socket_;
    QProcess proc_;
};

RuntimeClient::Options fastOptions()
{
    RuntimeClient::Options o;
    o.backoffMs = {50, 100, 200};
    return o;
}

} // namespace

class RuntimeClientTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir dir_;
    QString path(const QString& name) const { return dir_.filePath(name); }

private slots:
    void initTestCase()
    {
        QVERIFY(dir_.isValid());
        QVERIFY(QFile::setPermissions(dir_.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }

    // ---------------------------------------------------------------- framing

    void framerSplitsAndJoins()
    {
        LineFramer f;
        QVERIFY(f.append("{\"a\":1}\n{\"b\""));
        QByteArray line;
        QVERIFY(f.takeLine(line));
        QCOMPARE(line, QByteArray("{\"a\":1}"));
        QVERIFY(!f.takeLine(line));
        QVERIFY(f.append(":2}\r\n\n"));
        QVERIFY(f.takeLine(line));
        QCOMPARE(line, QByteArray("{\"b\":2}"));
        QVERIFY(f.takeLine(line));
        QCOMPARE(line, QByteArray());
        QCOMPARE(f.buffered(), 0);
    }

    void framerRejectsOversizeLines()
    {
        LineFramer f;
        QVERIFY(f.append(QByteArray(LineFramer::maxLine, 'x')));
        QVERIFY(!f.append("y"));
        LineFramer g;
        QVERIFY(!g.append(QByteArray(LineFramer::maxLine + 1, 'x') + "\n"));
    }

    // ---------------------------------------------------------------- validation

    void validationUsesMetadataOnly()
    {
        const QJsonObject taps{{QStringLiteral("id"), QStringLiteral("equalizer.tap_count")},
                               {QStringLiteral("type"), QStringLiteral("integer")},
                               {QStringLiteral("min"), 15}, {QStringLiteral("max"), 8191},
                               {QStringLiteral("step"), 1}, {QStringLiteral("parity"), QStringLiteral("odd")},
                               {QStringLiteral("description"), QStringLiteral("must be even (text is ignored)")}};
        QVERIFY(validateValue(taps, 1023, 48000).ok);
        QVERIFY(!validateValue(taps, 1024, 48000).ok);
        QVERIFY(!validateValue(taps, 1023.5, 48000).ok);
        QVERIFY(!validateValue(taps, 8193, 48000).ok);
        QVERIFY(!validateValue(taps, std::numeric_limits<double>::quiet_NaN(), 48000).ok);
        QVERIFY(!validateValue(taps, QStringLiteral("1023"), 48000).ok);

        QJsonObject damp{{QStringLiteral("id"), QStringLiteral("reverb.damping_frequency_hz")},
                         {QStringLiteral("type"), QStringLiteral("number")}, {QStringLiteral("min"), 500},
                         {QStringLiteral("max"), 20000}, {QStringLiteral("max_exclusive_rate_fraction"), 0.45}};
        QVERIFY(validateValue(damp, 19000, 44100).ok);
        QVERIFY(!validateValue(damp, 19845, 44100).ok);
        QVERIFY(validateValue(damp, 19845, 48000).ok);
        QVERIFY(validateValue(damp, 19845, 0).ok);   // rate unknown: left to the engine

        // Unknown metadata: no local verdict.
        QJsonObject odd = taps;
        odd.insert(QStringLiteral("parity"), QStringLiteral("prime"));
        QVERIFY(!validateValue(odd, 1024, 48000).checked);
        QJsonObject extra = taps;
        extra.insert(QStringLiteral("modulo"), 3);
        QVERIFY(!validateValue(extra, 1024, 48000).checked);
    }

    // ---------------------------------------------------------------- real simulator

    void connectsToTheSimulatorSocketPath()
    {
        const QString sock = path(QStringLiteral("sim.sock"));
        Sim sim(sock);
        QVERIFY2(sim.start(), "ciayn-control-sim did not start");
        RuntimeClient c(fastOptions());
        c.setPath(sock);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 5000);
        QCOMPARE(c.hello().value(QStringLiteral("protocol")).toInt(), 1);
        QCOMPARE(c.instanceId().size(), 32);
        bool got = false;
        QJsonObject status;
        QVERIFY(c.request(QStringLiteral("get_status"), {}, [&](const RuntimeResponse& r) {
            got = r.ok;
            status = r.result;
        }) != 0);
        QTRY_VERIFY_WITH_TIMEOUT(got, 3000);
        QCOMPARE(status.value(QStringLiteral("instance_id")).toString(), c.instanceId());
        // An engine error is a response, not a transport failure.
        RuntimeResponse err;
        bool gotErr = false;
        c.request(QStringLiteral("set_parameters"),
                  {{QStringLiteral("changes"),
                    QJsonArray{QJsonObject{{QStringLiteral("param"), QStringLiteral("limiter.ceiling_db")},
                                           {QStringLiteral("value"), 5}}}}},
                  [&](const RuntimeResponse& r) {
                      err = r;
                      gotErr = true;
                  });
        QTRY_VERIFY_WITH_TIMEOUT(gotErr, 3000);
        QVERIFY(!err.ok && !err.transportFailure);
        QCOMPARE(err.code, QStringLiteral("out_of_range"));
    }

    // ---------------------------------------------------------------- fake server

    void responseSplitByteByByte()
    {
        FakeServer s(path(QStringLiteral("split.sock")));
        s.handler = [](QLocalSocket* sock, const QJsonObject& req) {
            const QByteArray l = FakeServer::line(req, FakeServer::okResult(req));
            for (const char ch : l) {
                sock->write(&ch, 1);
                sock->flush();
            }
        };
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());
        c.setPath(s.path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        int answered = 0;
        for (int i = 0; i < 3; ++i)
            c.request(QStringLiteral("get_status"), {}, [&](const RuntimeResponse& r) { answered += r.ok ? 1 : 0; });
        QTRY_COMPARE_WITH_TIMEOUT(answered, 3, 3000);
        QCOMPARE(c.state(), RuntimeClient::State::Ready);
    }

    void fiveResponsesInOneChunk()
    {
        FakeServer s(path(QStringLiteral("chunk.sock")));
        QList<QJsonObject> held;
        QLocalSocket* sock = nullptr;
        s.handler = [&](QLocalSocket* so, const QJsonObject& req) {
            if (req.value(QStringLiteral("cmd")).toString() == QStringLiteral("hello")) {
                FakeServer::answer(so, req, FakeServer::okResult(req));
                return;
            }
            sock = so;
            held.append(req);
            if (held.size() == 5) {
                QByteArray all;
                for (const QJsonObject& r : held)
                    all += FakeServer::line(r, {});
                so->write(all);
                so->flush();
            }
        };
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());
        c.setPath(s.path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        QList<quint64> order;
        for (int i = 0; i < 5; ++i) {
            const quint64 id = c.request(QStringLiteral("get_status"), {}, [&order, i](const RuntimeResponse& r) {
                if (r.ok)
                    order << static_cast<quint64>(i);
            });
            QVERIFY(id != 0);
        }
        QTRY_COMPARE_WITH_TIMEOUT(order.size(), 5, 3000);
        QCOMPARE(order, (QList<quint64>{0, 1, 2, 3, 4}));
        QVERIFY(sock != nullptr);
    }

    void protocolErrorsDropAndReconnect_data()
    {
        QTest::addColumn<QByteArray>("reply");
        QTest::newRow("oversize line") << QByteArray(LineFramer::maxLine + 10, 'x');
        QTest::newRow("invalid json") << QByteArray("{not json}\n");
        QTest::newRow("id mismatch") << QByteArray("{\"v\":1,\"id\":999,\"ok\":true,\"result\":{}}\n");
    }

    void protocolErrorsDropAndReconnect()
    {
        QFETCH(QByteArray, reply);
        FakeServer s(path(QStringLiteral("err.sock")));
        s.handler = [&](QLocalSocket* so, const QJsonObject& req) {
            if (req.value(QStringLiteral("cmd")).toString() == QStringLiteral("hello"))
                FakeServer::answer(so, req, FakeServer::okResult(req));
            else {
                so->write(reply);
                so->flush();
            }
        };
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());
        c.setPath(s.path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        RuntimeResponse got;
        bool called = false;
        c.request(QStringLiteral("get_status"), {}, [&](const RuntimeResponse& r) {
            got = r;
            called = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(called, 3000);
        QVERIFY(got.transportFailure);
        QVERIFY(c.lastError().contains(QStringLiteral("protocol error")));
        // Reconnects on its own.
        QTRY_VERIFY_WITH_TIMEOUT(c.ready() && s.connections >= 2, 3000);
    }

    void timeoutFailsRequestAndReconnects()
    {
        FakeServer s(path(QStringLiteral("silent.sock")));
        s.handler = [](QLocalSocket* so, const QJsonObject& req) {
            if (req.value(QStringLiteral("cmd")).toString() == QStringLiteral("hello"))
                FakeServer::answer(so, req, FakeServer::okResult(req));
            // everything else: no answer
        };
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());   // default 3 s request timeout
        c.setPath(s.path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        QElapsedTimer t;
        t.start();
        int failures = 0;
        for (int i = 0; i < 2; ++i)
            c.request(QStringLiteral("get_status"), {}, [&](const RuntimeResponse& r) {
                failures += r.transportFailure ? 1 : 0;
            });
        QTRY_COMPARE_WITH_TIMEOUT(failures, 2, 6000);
        QVERIFY2(t.elapsed() >= 2900 && t.elapsed() < 4500, qPrintable(QString::number(t.elapsed())));
        QTRY_VERIFY_WITH_TIMEOUT(c.ready() && s.connections >= 2, 3000);
    }

    void serverCloseFailsOutstandingThenReconnects()
    {
        auto s = std::make_unique<FakeServer>(path(QStringLiteral("close.sock")));
        QLocalSocket* last = nullptr;
        s->handler = [&](QLocalSocket* so, const QJsonObject& req) {
            if (req.value(QStringLiteral("cmd")).toString() == QStringLiteral("hello"))
                FakeServer::answer(so, req, FakeServer::okResult(req));
            else
                last = so;   // hold the request
        };
        QVERIFY(s->listen());
        RuntimeClient c(fastOptions());
        QSignalSpy lost(&c, &RuntimeClient::connectionLost);
        c.setPath(s->path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        int failures = 0;
        for (int i = 0; i < 3; ++i)
            c.request(QStringLiteral("set_parameters"), {}, [&](const RuntimeResponse& r) {
                failures += r.transportFailure ? 1 : 0;
            });
        QTRY_VERIFY_WITH_TIMEOUT(last != nullptr, 3000);
        s->close();
        s.reset();
        QTRY_COMPARE_WITH_TIMEOUT(failures, 3, 3000);
        QVERIFY(!lost.isEmpty() && lost.first().at(1).toBool());
        QVERIFY(!c.ready());
        QCOMPARE(c.request(QStringLiteral("get_status"), {}, [](const RuntimeResponse&) {}), quint64{0});
        // The server comes back: the client reconnects by itself.
        FakeServer again(path(QStringLiteral("close.sock")));
        QVERIFY(again.listen());
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 5000);
    }

    void unsupportedProtocolDoesNotRetry()
    {
        FakeServer s(path(QStringLiteral("v2.sock")));
        s.handler = [](QLocalSocket* so, const QJsonObject& req) {
            FakeServer::answer(so, req, QJsonObject{{QStringLiteral("protocol"), 2}});
        };
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());
        c.setPath(s.path_);
        QTRY_COMPARE_WITH_TIMEOUT(c.state(), RuntimeClient::State::Unsupported, 3000);
        QTest::qWait(1500);
        QCOMPARE(s.connections, 1);
        QVERIFY(c.lastError().contains(QStringLiteral("unsupported")));
    }

    void idleDropReconnectsSilently()
    {
        FakeServer s(path(QStringLiteral("idle.sock")));
        QVERIFY(s.listen());
        RuntimeClient c(fastOptions());
        QSignalSpy lost(&c, &RuntimeClient::connectionLost);
        c.setPath(s.path_);
        QTRY_VERIFY_WITH_TIMEOUT(c.ready(), 3000);
        // The server's idle timeout closes a connection with nothing pending.
        s.sockets.first()->disconnectFromServer();
        QTRY_VERIFY_WITH_TIMEOUT(!lost.isEmpty(), 3000);
        QVERIFY(!lost.first().at(1).toBool());   // nothing was outstanding
        QTRY_VERIFY_WITH_TIMEOUT(c.ready() && s.connections == 2, 3000);
    }
};

QTEST_GUILESS_MAIN(RuntimeClientTest)
#include "runtime_client_test.moc"
