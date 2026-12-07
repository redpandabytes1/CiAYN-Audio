// SPDX-License-Identifier: GPL-3.0-or-later
// EngineControl (Milestone 16) against the real ciayn-control-sim:
// discovery, live sets, coalescing, EQ request shape, own / foreign
// supersession, rejection, pending while suspended, reconfiguration
// confirmation, presets (live, no restart), disconnect and restart, stale
// tickets across an engine restart (10a), uncertain outcomes through a
// dropping relay (10b; "e": a saved preset's load_config, M17), local validation (11), metadata vs. the engine's
// own validation (11a) and the polling budget (12).
//
// "Another client" is a separate RuntimeClient connection, like ciayn-ctl.

#include "ciayn_controller.h"
#include "engine_control.h"
#include "preset_manager.h"
#include "runtime_client.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <cmath>
#include <limits>
#include <memory>

#ifndef CIAYN_CONTROL_SIM
#define CIAYN_CONTROL_SIM ""
#endif
#ifndef CIAYN_PRESET_INFO_TOOL
#define CIAYN_PRESET_INFO_TOOL ""
#endif
#ifndef CIAYN_FAKE_HELPER_RUNNING
#define CIAYN_FAKE_HELPER_RUNNING ""
#endif

using namespace ciayn::gui;
using Ui = EngineControl::Ui;

namespace {

class Sim {
public:
    Sim(const QString& socket, QStringList extra = {}) : socket_(socket), extra_(std::move(extra)) {}
    ~Sim() { stop(); }
    bool start()
    {
        proc_.setProgram(QStringLiteral(CIAYN_CONTROL_SIM));
        proc_.setArguments(QStringList{QStringLiteral("--socket"), socket_} + extra_);
        proc_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        proc_.start();
        if (!proc_.waitForStarted(5000))
            return false;
        QElapsedTimer t;
        t.start();
        QByteArray out;
        while (t.elapsed() < 5000) {
            proc_.waitForReadyRead(100);
            out += proc_.readAllStandardOutput();
            if (out.contains("READY"))
                return true;
        }
        return false;
    }
    void kill()   // SIGKILL: no clean shutdown
    {
        proc_.kill();
        proc_.waitForFinished(3000);
        QFile::remove(socket_);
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
    QStringList extra_;
    QProcess proc_;
};

// A synchronous second client (the role ciayn-ctl plays).
class Other {
public:
    explicit Other(const QString& path)
    {
        RuntimeClient::Options o;
        o.backoffMs = {50, 100};
        client = std::make_unique<RuntimeClient>(o);
        client->setPath(path);
    }
    bool ready() { return QTest::qWaitFor([&] { return client->ready(); }, 5000); }
    RuntimeResponse call(const QString& cmd, const QJsonObject& args = {})
    {
        if (!ready())
            return {};
        RuntimeResponse out;
        bool done = false;
        client->request(cmd, args, [&](const RuntimeResponse& r) {
            out = r;
            done = true;
        });
        if (!QTest::qWaitFor([&] { return done; }, 5000))
            out.message = QStringLiteral("no response");
        return out;
    }
    RuntimeResponse set(const QString& param, const QJsonValue& value, bool allow = false)
    {
        QJsonObject a{{QStringLiteral("changes"),
                       QJsonArray{QJsonObject{{QStringLiteral("param"), param}, {QStringLiteral("value"), value}}}}};
        if (allow)
            a.insert(QStringLiteral("allow_reconfigure"), true);
        return call(QStringLiteral("set_parameters"), a);
    }
    QJsonValue value(const QString& param)
    {
        const RuntimeResponse r = call(QStringLiteral("get_parameters"));
        for (const QJsonValue& p : r.result.value(QStringLiteral("parameters")).toArray())
            if (p.toObject().value(QStringLiteral("id")).toString() == param)
                return p.toObject().value(QStringLiteral("value"));
        return {};
    }
    QJsonObject status() { return call(QStringLiteral("get_status")).result; }
    qint64 issued()
    {
        return status().value(QStringLiteral("tickets")).toObject().value(QStringLiteral("issued")).toInteger(-1);
    }
    std::unique_ptr<RuntimeClient> client;
};

// A relay between the GUI and the simulator, line by line, that can drop a
// GUI connection at a chosen moment (10b) and stop accepting connections.
class DropProxy : public QObject {
public:
    // DropOthersDelayResponse: when this connection sends the command, every
    // other GUI connection is dropped and this command's response (with the
    // ones after it, in order) is delivered 300 ms later: an answer in flight
    // across a lost connection.
    enum class Arm { None, BeforeForward, AfterResponse, DropOthersDelayResponse };

    DropProxy(const QString& path, const QString& upstream) : path_(path), upstream_(upstream)
    {
        connect(&server_, &QLocalServer::newConnection, this, &DropProxy::onNew);
    }
    ~DropProxy() override
    {
        dropAll();
        qDeleteAll(dead_);
    }
    bool listen()
    {
        QLocalServer::removeServer(path_);
        return server_.listen(path_);
    }
    void stopAccepting()
    {
        server_.close();
        QFile::remove(path_);
    }
    void dropAll()
    {
        const auto pairs = pairs_;
        for (Pair* p : pairs)
            closePair(p);
    }
    void arm(Arm a, const QString& cmd)
    {
        arm_ = a;
        armCmd_ = cmd;
    }

    int forwarded(const QString& cmd) const { return forwardedCount_.value(cmd); }
    int maxOutstandingMutations{0};
    bool fired{false};
    bool upstreamAnswered{false};
    bool delayedDelivered{false};

private:
    struct Pair {
        QLocalSocket* down;
        QLocalSocket* up;
        QByteArray downBuf;
        QByteArray upBuf;
        QByteArray held;              // requests before upstream connected
        qint64 dropOnId{-1};
        qint64 delayId{-1};
        bool delaying{false};
        QByteArray delayed;           // responses held in order
        QList<qint64> mutationIds;
    };

    void onNew()
    {
        while (QLocalSocket* down = server_.nextPendingConnection()) {
            auto* p = new Pair{down, new QLocalSocket(this), {}, {}, {}, -1, -1, false, {}, {}};
            pairs_.append(p);
            connect(p->up, &QLocalSocket::connected, this, [p] {
                p->up->write(p->held);
                p->held.clear();
            });
            connect(down, &QLocalSocket::readyRead, this, [this, p] { fromDown(p); });
            connect(p->up, &QLocalSocket::readyRead, this, [this, p] { fromUp(p); });
            connect(down, &QLocalSocket::disconnected, this, [this, p] { closePair(p); });
            connect(p->up, &QLocalSocket::disconnected, this, [this, p] { closePair(p); });
            p->up->connectToServer(upstream_);
        }
    }

    void fromDown(Pair* p)
    {
        p->downBuf += p->down->readAll();
        qsizetype nl;
        while ((nl = p->downBuf.indexOf('\n')) >= 0) {
            const QByteArray line = p->downBuf.left(nl + 1);
            p->downBuf.remove(0, nl + 1);
            const QJsonObject req = QJsonDocument::fromJson(line).object();
            const QString cmd = req.value(QStringLiteral("cmd")).toString();
            const qint64 id = req.value(QStringLiteral("id")).toInteger();
            if (arm_ != Arm::None && cmd == armCmd_) {
                const Arm a = arm_;
                arm_ = Arm::None;
                fired = true;
                if (a == Arm::BeforeForward) {
                    closePair(p);
                    return;
                }
                if (a == Arm::DropOthersDelayResponse) {
                    const auto others = pairs_;
                    for (Pair* o : others)
                        if (o != p)
                            closePair(o);
                    p->delayId = id;
                } else {
                    p->dropOnId = id;
                }
            }
            if (cmd == QStringLiteral("set_parameters") || cmd == QStringLiteral("load_preset")
                || cmd == QStringLiteral("load_config")) {
                p->mutationIds << id;
                maxOutstandingMutations = std::max(maxOutstandingMutations, static_cast<int>(p->mutationIds.size()));
            }
            forwardedCount_[cmd] += 1;
            if (p->up->state() == QLocalSocket::ConnectedState)
                p->up->write(line);
            else
                p->held += line;
        }
    }

    void fromUp(Pair* p)
    {
        p->upBuf += p->up->readAll();
        qsizetype nl;
        while ((nl = p->upBuf.indexOf('\n')) >= 0) {
            const QByteArray line = p->upBuf.left(nl + 1);
            p->upBuf.remove(0, nl + 1);
            const qint64 id = QJsonDocument::fromJson(line).object().value(QStringLiteral("id")).toInteger();
            p->mutationIds.removeAll(id);
            if (id == p->dropOnId) {
                upstreamAnswered = true;   // the engine accepted and answered
                closePair(p);              // ...but the GUI never sees it
                return;
            }
            if (id == p->delayId) {
                // Hold this response and every later one (the client
                // expects them in request order), then release them.
                p->delayId = -1;
                p->delaying = true;
                QTimer::singleShot(300, this, [this, p] {
                    if (!pairs_.contains(p))
                        return;
                    p->delaying = false;
                    p->down->write(p->delayed);
                    p->delayed.clear();
                    delayedDelivered = true;
                });
            }
            if (p->delaying) {
                p->delayed += line;
                continue;
            }
            p->down->write(line);
        }
    }

    void closePair(Pair* p)
    {
        if (!pairs_.removeOne(p))
            return;
        // Called from the pair's own slots: nothing is freed here (the
        // sockets go with deleteLater, the record with the proxy).
        p->down->disconnect(this);
        p->up->disconnect(this);
        p->down->abort();
        p->up->abort();
        p->down->deleteLater();
        p->up->deleteLater();
        dead_.append(p);
    }

    QString path_;
    QString upstream_;
    QLocalServer server_;
    QList<Pair*> pairs_;
    QList<Pair*> dead_;
    Arm arm_{Arm::None};
    QString armCmd_;
    QHash<QString, int> forwardedCount_;
};

EngineControl::Options fast()
{
    EngineControl::Options o;
    o.client.backoffMs = {50, 100, 200};
    return o;
}

int countSent(const RuntimeClient& c, const QString& cmd)
{
    int n = 0;
    for (const auto& s : c.sentLog())
        n += s.cmd == cmd ? 1 : 0;
    return n;
}

QString ui(const EngineControl& e, const QString& id)
{
    return EngineControl::uiName(e.uiState(id));
}

double num(const EngineControl& e, const QString& id)
{
    return e.param(id).value(QStringLiteral("value")).toDouble();
}

double engineNum(const EngineControl& e, const QString& id)
{
    return e.param(id).value(QStringLiteral("engineValue")).toDouble();
}

QVariantList oneBand(double f, double g, double bw)
{
    return {QVariantMap{{QStringLiteral("frequency_hz"), f}, {QStringLiteral("gain_db"), g},
                        {QStringLiteral("bandwidth_octaves"), bw}}};
}

} // namespace

class EngineControlTest : public QObject {
    Q_OBJECT

private:
    QTemporaryDir dir_;
    int n_{0};
    QString sock() { return dir_.filePath(QStringLiteral("s%1.sock").arg(++n_)); }

    static bool waitConnected(EngineControl& e, int ms = 5000)
    {
        return QTest::qWaitFor([&] { return e.connected() && e.sampleRate() > 0; }, ms);
    }
    static bool waitUi(EngineControl& e, const QString& id, const QString& state, int ms = 5000)
    {
        return QTest::qWaitFor([&] { return ui(e, id) == state; }, ms);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(dir_.isValid());
        QVERIFY(QFile::setPermissions(dir_.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        // Hermetic: the simulators started here must never see the user's
        // own preset library (~/.config/CiAYN/presets).
        const QString config = dir_.filePath(QStringLiteral("xdg-config"));
        QVERIFY(QDir().mkpath(config));
        qputenv("XDG_CONFIG_HOME", config.toUtf8());
        qunsetenv("CIAYN_PRESET_DIR");
    }

    // 1. Every parameter, verbatim from get_parameters.
    void discovery()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        Other other(s);
        const RuntimeResponse r = other.call(QStringLiteral("get_parameters"));
        const QJsonArray params = r.result.value(QStringLiteral("parameters")).toArray();
        QCOMPARE(params.size(), 26);
        QCOMPARE(e.parameterIds().size(), 26);
        for (const QJsonValue& v : params) {
            const QJsonObject p = v.toObject();
            const QString id = p.value(QStringLiteral("id")).toString();
            const QVariantMap m = e.param(id);
            for (auto it = p.begin(); it != p.end(); ++it) {
                if (it.key() == QStringLiteral("state"))
                    QCOMPARE(m.value(QStringLiteral("engineState")).toString(), it.value().toString());
                else if (it.key() == QStringLiteral("value"))
                    QCOMPARE(QJsonValue::fromVariant(m.value(QStringLiteral("value"))), it.value());
                else
                    QVERIFY2(QJsonValue::fromVariant(m.value(it.key())) == it.value(),
                             qPrintable(id + QLatin1Char('.') + it.key()));
            }
            QCOMPARE(m.value(QStringLiteral("reconfigure")).toBool(),
                     p.value(QStringLiteral("class")).toString() == QStringLiteral("reconfigure"));
        }
        QCOMPARE(e.instanceId().size(), 32);
        QCOMPARE(e.preset(), QStringLiteral("neutral"));
        QVERIFY(e.eqLive());
    }

    // 2. A live set: the engine value changes only when the ticket says so.
    void liveSet()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        bool answered = false;
        bool appliedEarly = false;
        connect(&e, &EngineControl::mutationAnswered, this, [&] { answered = true; });
        connect(&e, &EngineControl::paramStateChanged, this, [&](const QString&, const QString& st) {
            if (st == QStringLiteral("applied") && !answered)
                appliedEarly = true;
        });
        const double initial = engineNum(e, QStringLiteral("limiter.ceiling_db"));
        QCOMPARE(e.setValue(QStringLiteral("limiter.ceiling_db"), -7.5), QString());
        QCOMPARE(num(e, QStringLiteral("limiter.ceiling_db")), -7.5);           // shown as requested
        QCOMPARE(engineNum(e, QStringLiteral("limiter.ceiling_db")), initial);   // not yet the engine's
        QVERIFY(waitUi(e, QStringLiteral("limiter.ceiling_db"), QStringLiteral("applied")));
        QVERIFY(!appliedEarly);
        QCOMPARE(engineNum(e, QStringLiteral("limiter.ceiling_db")), -7.5);
        Other other(s);
        QCOMPARE(other.value(QStringLiteral("limiter.ceiling_db")).toDouble(), -7.5);
        QTRY_VERIFY(e.presetModified());
        QCOMPARE(e.presetText(), QStringLiteral("neutral (modified)"));
    }

    // 3. Coalescing: latest wins, one mutation in flight.
    void coalescing()
    {
        const QString s = sock();
        const QString px = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        DropProxy proxy(px, s);
        QVERIFY(proxy.listen());
        EngineControl e(fast());
        e.setSocketPath(px);
        QVERIFY(waitConnected(e));
        e.controlClient().clearSentLog();
        const QStringList ids{QStringLiteral("surround.width"), QStringLiteral("reverb.dry"),
                              QStringLiteral("clarity.intensity")};
        double last[3] = {};
        for (int i = 0; i < 200; ++i) {
            const int k = i % 3;
            last[k] = std::round(1000.0 * (0.5 + 0.5 * std::sin(i * 0.1))) / 1000.0;
            QCOMPARE(e.setValue(ids[k], last[k], true), QString());
            QTest::qWait(10);
        }
        QVERIFY(QTest::qWaitFor([&] { return e.settled(); }, 5000));
        const int requests = countSent(e.controlClient(), QStringLiteral("set_parameters"));
        qInfo("200 updates -> %d set_parameters requests; max in flight (relay): %d", requests,
              proxy.maxOutstandingMutations);
        QVERIFY(requests <= 70);
        QCOMPARE(proxy.maxOutstandingMutations, 1);
        Other other(s);
        for (int k = 0; k < 3; ++k) {
            QCOMPARE(other.value(ids[k]).toDouble(), last[k]);
            QCOMPARE(engineNum(e, ids[k]), last[k]);
        }
    }

    // 4. Equalizer parameters always travel alone.
    void eqRequestShape()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        e.controlClient().clearSentLog();
        QVariantList lastBands;
        for (int i = 0; i < 100; ++i) {
            lastBands = oneBand(1000.0 + 10 * i, (i % 13) - 6.0, 1.0);
            QCOMPARE(e.setValue(QStringLiteral("equalizer.bands"), lastBands, i < 99), QString());
            if (i % 10 == 0)
                e.setValue(QStringLiteral("surround.width"), 0.5 + i / 400.0, true);
            if (i % 25 == 0)
                e.setValue(QStringLiteral("equalizer.kaiser_beta"), 5.0 + i / 50.0, true);
            QTest::qWait(10);
        }
        e.endDrag(QStringLiteral("equalizer.bands"));
        QVERIFY(QTest::qWaitFor([&] { return e.settled(); }, 8000));
        int eqRequests = 0;
        for (const auto& sent : e.controlClient().sentLog()) {
            if (sent.cmd != QStringLiteral("set_parameters"))
                continue;
            const QJsonArray changes = sent.args.value(QStringLiteral("changes")).toArray();
            bool hasEq = false;
            for (const QJsonValue& c : changes)
                hasEq = hasEq || c.toObject().value(QStringLiteral("param")).toString().startsWith(QStringLiteral("equalizer."));
            if (hasEq) {
                ++eqRequests;
                QCOMPARE(changes.size(), 1);
            }
        }
        qInfo("100 band edits -> %d equalizer requests", eqRequests);
        Other other(s);
        QCOMPARE(other.value(QStringLiteral("equalizer.bands")), QJsonValue::fromVariant(lastBands));
        QCOMPARE(QJsonValue::fromVariant(e.param(QStringLiteral("equalizer.bands")).value(QStringLiteral("value"))),
                 QJsonValue::fromVariant(lastBands));
    }

    // 5. Supersession by our own later ticket is progress; by another
    //    client it is shown as such, and the value refreshes.
    void superseded()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        Other other(s);
        const QString c = QStringLiteral("limiter.ceiling_db");
        QStringList seen;
        connect(&e, &EngineControl::paramStateChanged, this, [&](const QString& id, const QString& st) {
            if (id == c)
                seen << st;
        });
        QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        e.setValue(c, -4.0);
        QVERIFY(waitUi(e, c, QStringLiteral("pending")));
        e.setValue(c, -6.0);
        QVERIFY(QTest::qWaitFor([&] { return ui(e, c) == QStringLiteral("pending") && e.trackedTickets().size() == 2; }, 5000));
        QVERIFY(other.call(QStringLiteral("sim_resume")).ok);
        QVERIFY(waitUi(e, c, QStringLiteral("applied")));
        QCOMPARE(engineNum(e, c), -6.0);
        QVERIFY2(!seen.contains(QStringLiteral("superseded")) && !seen.contains(QStringLiteral("rejected")),
                 qPrintable(seen.join(QLatin1Char(','))));
        QTRY_VERIFY(e.trackedTickets().isEmpty());

        // Another client supersedes our pending change.
        QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        e.setValue(c, -8.0);
        QVERIFY(waitUi(e, c, QStringLiteral("pending")));
        QVERIFY(other.set(c, -9.0).ok);
        QVERIFY(other.call(QStringLiteral("sim_resume")).ok);
        QVERIFY(waitUi(e, c, QStringLiteral("superseded")));
        QCOMPARE(e.param(c).value(QStringLiteral("message")).toString(), QStringLiteral("Changed by another client"));
        QTRY_COMPARE(engineNum(e, c), -9.0);
        QCOMPARE(num(e, c), -9.0);

        // A change by another client while we are idle is picked up too.
        QVERIFY(other.set(QStringLiteral("reverb.wet"), 0.25).ok);
        QTRY_COMPARE_WITH_TIMEOUT(engineNum(e, QStringLiteral("reverb.wet")), 0.25, 4000);
    }

    // 6. Rejected tickets: the engine's message, the value reverts.
    void rejected()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        Other other(s);
        const QString la = QStringLiteral("limiter.lookahead_ms");
        QVERIFY(other.call(QStringLiteral("sim_fail_next_prepare"), {{QStringLiteral("count"), 1}}).ok);
        QCOMPARE(e.setValue(la, 3.0), QString());
        e.applyStaged(la);
        e.confirm();
        QVERIFY(waitUi(e, la, QStringLiteral("rejected")));
        QVERIFY(e.param(la).value(QStringLiteral("message")).toString().contains(QStringLiteral("rolled back")));
        QCOMPARE(num(e, la), 5.0);
        QCOMPARE(other.value(la).toDouble(), 5.0);

        const QString bands = QStringLiteral("equalizer.bands");
        QVERIFY(other.call(QStringLiteral("sim_fail_next_design"), {{QStringLiteral("mode"), QStringLiteral("fail")}}).ok);
        e.setValue(bands, oneBand(2000, 4, 1));
        QVERIFY(waitUi(e, bands, QStringLiteral("rejected")));
        QCOMPARE(e.param(bands).value(QStringLiteral("value")).toList().size(), 0);
        QCOMPARE(other.value(bands).toArray().size(), 0);
    }

    // 7. Pending while nothing plays; slower ticket polling meanwhile.
    void pendingWhileSuspended()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        Other other(s);
        QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        QTRY_COMPARE_WITH_TIMEOUT(e.engineState(), QStringLiteral("suspended"), 3000);
        const QString w = QStringLiteral("reverb.wet");
        e.setValue(w, 0.4);
        QVERIFY(waitUi(e, w, QStringLiteral("pending")));
        QTRY_VERIFY(e.param(w).value(QStringLiteral("message")).toString().contains(QStringLiteral("nothing is playing")));
        e.monitorClient().clearSentLog();
        QTest::qWait(3000);
        const int polls = countSent(e.monitorClient(), QStringLiteral("get_ticket"));
        qInfo("get_ticket while suspended: %d in 3 s", polls);
        QVERIFY(polls >= 2 && polls <= 4);
        QCOMPARE(ui(e, w), QStringLiteral("pending"));
        QVERIFY(other.call(QStringLiteral("sim_resume")).ok);
        QVERIFY(waitUi(e, w, QStringLiteral("applied")));
        QCOMPARE(engineNum(e, w), 0.4);
    }

    // 8. Reconfiguration only after confirmation.
    void reconfigureConfirmation()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        QSignalSpy asked(&e, &EngineControl::confirmationRequested);
        const QString la = QStringLiteral("limiter.lookahead_ms");
        e.controlClient().clearSentLog();
        QCOMPARE(e.setValue(la, 3.0), QString());
        QCOMPARE(ui(e, la), QStringLiteral("staged"));
        QCOMPARE(num(e, la), 3.0);
        QTest::qWait(300);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("set_parameters")), 0);
        e.applyStaged(la);
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().first().toMap().value(QStringLiteral("param")).toString(), la);
        e.cancelConfirmation();
        QTest::qWait(300);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("set_parameters")), 0);
        QCOMPARE(ui(e, la), QStringLiteral("idle"));
        QCOMPARE(num(e, la), 5.0);

        const int before = e.latencySamples();
        e.setValue(la, 3.0);
        e.applyStaged(la);
        e.confirm();
        QVERIFY(waitUi(e, la, QStringLiteral("applied")));
        int sent = 0;
        for (const auto& x : e.controlClient().sentLog())
            if (x.cmd == QStringLiteral("set_parameters")) {
                ++sent;
                QVERIFY(x.args.value(QStringLiteral("allow_reconfigure")).toBool());
                QCOMPARE(x.args.value(QStringLiteral("changes")).toArray().size(), 1);
            }
        QCOMPARE(sent, 1);
        QTRY_VERIFY(e.notice().contains(QStringLiteral("Reconfigured")));
        qInfo("notice: %s", qPrintable(e.notice()));
        QVERIFY(e.notice().contains(QStringLiteral("Reconfigured in ")) && e.notice().contains(QStringLiteral("latency")));
        QTRY_COMPARE(e.latencySamples(), before - 96);   // 2 ms less lookahead at 48 kHz
    }

    // 9. Presets load live; the helper is never asked to restart.
    void presets()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        const QString log = dir_.filePath(QStringLiteral("helper.log"));
        qputenv("CIAYN_TEST_SOCKET", s.toUtf8());
        qputenv("CIAYN_FAKE_LOG", log.toUtf8());
        qputenv("CIAYN_PRESET_INFO", CIAYN_PRESET_INFO_TOOL);
        CiaynController::Config cfg;
        cfg.helperPath = QStringLiteral(CIAYN_FAKE_HELPER_RUNNING);
        cfg.pollIntervalMs = 500;
        CiaynController controller(cfg, nullptr);
        EngineControl e(fast());
        e.attachController(&controller);
        QVERIFY(waitConnected(e, 8000));
        QCOMPARE(e.socketPath(), s);
        QSignalSpy asked(&e, &EngineControl::confirmationRequested);
        QSignalSpy restartAsked(&controller, &CiaynController::presetConfirmationRequested);
        controller.requestPreset(QStringLiteral("demo"));   // the Dashboard's path
        QTRY_COMPARE(asked.size(), 1);
        QCOMPARE(asked.first().first().toMap().value(QStringLiteral("kind")).toString(), QStringLiteral("preset"));
        e.confirm();
        QTRY_COMPARE_WITH_TIMEOUT(e.preset(), QStringLiteral("demo"), 5000);
        QTRY_VERIFY(e.notice().contains(QStringLiteral("loaded")));
        QCOMPARE(e.presetText(), QStringLiteral("demo"));
        QCOMPARE(controller.runningPreset(), QStringLiteral("demo"));
        QCOMPARE(controller.selectedPreset(), QStringLiteral("demo"));
        QCOMPARE(restartAsked.size(), 0);
        e.setValue(QStringLiteral("surround.width"), 0.7);
        QTRY_COMPARE(e.presetText(), QStringLiteral("demo (modified)"));
        // The pages' derived values follow the values in effect.
        QTRY_VERIFY_WITH_TIMEOUT(controller.presetInfoLive()
                                     && std::abs(controller.presetInfo().value(QStringLiteral("effects")).toMap()
                                                     .value(QStringLiteral("surround")).toMap()
                                                     .value(QStringLiteral("width")).toDouble() - 0.7) < 1e-9,
                                 8000);
        QFile f(log);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString calls = QString::fromUtf8(f.readAll());
        // No routing restart or enable command: checked on each logged
        // command word (v1.1 parameter values such as "reverb.enabled"
        // appear in preset-info arguments).
        bool routingCalled = false;
        for (const QString& line : calls.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            const QString command = line.section(QLatin1Char(' '), 0, 0);
            routingCalled = routingCalled || command == QStringLiteral("restart")
                            || command == QStringLiteral("enable");
        }
        QVERIFY2(!routingCalled && !calls.contains(QStringLiteral("restart")), qPrintable(calls));
        QVERIFY(calls.contains(QStringLiteral("--values")));
        qunsetenv("CIAYN_TEST_SOCKET");
        qunsetenv("CIAYN_FAKE_LOG");
    }

    // 10. Engine gone: disconnected, stale, nothing sent; back: fresh values.
    void disconnectAndRestart()
    {
        const QString s = sock();
        auto sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        e.setValue(QStringLiteral("reverb.wet"), 0.3);
        QVERIFY(waitUi(e, QStringLiteral("reverb.wet"), QStringLiteral("applied")));
        const QString oldInstance = e.instanceId();
        sim->kill();
        QTRY_VERIFY_WITH_TIMEOUT(!e.connected(), 3000);
        QVERIFY(e.connection() != EngineControl::Connected);
        QVERIFY(!e.param(QStringLiteral("reverb.wet")).value(QStringLiteral("enabled")).toBool());
        QVERIFY(e.param(QStringLiteral("reverb.wet")).value(QStringLiteral("stale")).toBool());
        e.controlClient().clearSentLog();
        e.monitorClient().clearSentLog();
        QVERIFY(!e.setValue(QStringLiteral("reverb.wet"), 0.5).isEmpty());
        QTest::qWait(1000);
        QCOMPARE(e.controlClient().sentLog().size(), 0);
        QCOMPARE(e.monitorClient().sentLog().size(), 0);
        sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        QVERIFY(waitConnected(e, 8000));
        QVERIFY(e.instanceId() != oldInstance);
        QCOMPARE(num(e, QStringLiteral("reverb.wet")), 0.0);   // the new engine's value
    }

    // 10c. One connection lost, the other still answers: a ticket poll that
    // was in flight on the monitor connection when the control connection
    // dropped must not turn the "unknown" outcome back into "pending" while
    // the engine is not connected (found by the v1.0.0 regression under
    // parallel load).
    void ticketAnswerAfterControlLost()
    {
        const QString s = sock();
        const QString px = sock();
        auto sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        DropProxy proxy(px, s);
        QVERIFY(proxy.listen());
        EngineControl e(fast());
        e.setSocketPath(px);
        QVERIFY(waitConnected(e));
        {
            Other other(s);
            QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        }
        const QStringList abc{QStringLiteral("reverb.wet"), QStringLiteral("surround.width"),
                              QStringLiteral("clarity.intensity")};
        const double vals[3] = {0.3, 0.6, 0.9};
        for (int i = 0; i < 3; ++i) {
            e.setValue(abc[i], vals[i]);
            QVERIFY(waitUi(e, abc[i], QStringLiteral("pending")));
        }
        proxy.stopAccepting();   // nothing reconnects during the check
        QStringList afterLoss;   // every state change while not connected
        connect(&e, &EngineControl::paramStateChanged, this, [&](const QString& id, const QString& st) {
            if (!e.connected())
                afterLoss << id + QLatin1Char('=') + st;
        });
        proxy.arm(DropProxy::Arm::DropOthersDelayResponse, QStringLiteral("get_ticket"));
        QTRY_VERIFY_WITH_TIMEOUT(proxy.fired, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!e.connected(), 3000);
        for (const QString& id : abc)
            QCOMPARE(ui(e, id), QStringLiteral("unknown"));
        QTRY_VERIFY_WITH_TIMEOUT(proxy.delayedDelivered, 3000);
        QTest::qWait(200);   // the late "pending" answer has been processed
        QVERIFY(!e.connected());
        for (const QString& id : abc)
            QCOMPARE(ui(e, id), QStringLiteral("unknown"));
        QVERIFY2(afterLoss.filter(QStringLiteral("=pending")).isEmpty(), qPrintable(afterLoss.join(u' ')));
    }

    // 10a. Ticket ids of a new process are never matched to old tickets.
    void staleTicketsAcrossRestart()
    {
        const QString s = sock();
        const QString px = sock();
        auto sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        DropProxy proxy(px, s);
        QVERIFY(proxy.listen());
        EngineControl e(fast());
        e.setSocketPath(px);
        QVERIFY(waitConnected(e));
        {
            Other other(s);
            QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        }
        const QStringList abc{QStringLiteral("reverb.wet"), QStringLiteral("surround.width"),
                              QStringLiteral("clarity.intensity")};
        const double vals[3] = {0.3, 0.6, 0.9};
        for (int i = 0; i < 3; ++i) {
            e.setValue(abc[i], vals[i]);
            QVERIFY(waitUi(e, abc[i], QStringLiteral("pending")));
        }
        QCOMPARE(e.trackedTickets(), (QList<quint64>{1, 2, 3}));
        const QString oldInstance = e.instanceId();
        // Connection lost, not yet back.
        proxy.stopAccepting();
        proxy.dropAll();
        QTRY_VERIFY(!e.connected());
        for (const QString& id : abc)
            QCOMPARE(ui(e, id), QStringLiteral("unknown"));
        QCOMPARE(e.trackedTickets(), (QList<quint64>{1, 2, 3}));   // held for the old instance
        // The engine is killed and replaced; another client gets ticket ids
        // 1-3 on the new process, for other parameters and values.
        sim->kill();
        sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        {
            Other other(s);
            QVERIFY(other.set(QStringLiteral("reverb.dry"), 0.5).ok);
            QVERIFY(other.set(QStringLiteral("limiter.release_ms"), 300).ok);
            QVERIFY(other.set(QStringLiteral("clarity.attack_ms"), 20).ok);
            QCOMPARE(other.issued(), 3);
        }
        QStringList seenStates;
        connect(&e, &EngineControl::paramStateChanged, this,
                [&](const QString& id, const QString& st) { seenStates << id + QLatin1Char('=') + st; });
        e.monitorClient().clearSentLog();
        e.controlClient().clearSentLog();
        QVERIFY(proxy.listen());
        QVERIFY(waitConnected(e, 8000));
        QVERIFY(e.instanceId() != oldInstance);
        QTest::qWait(1500);
        QCOMPARE(countSent(e.monitorClient(), QStringLiteral("get_ticket")), 0);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("set_parameters")), 0);   // nothing replayed
        QVERIFY(e.trackedTickets().isEmpty());
        for (const QString& id : abc) {
            QCOMPARE(ui(e, id), QStringLiteral("restarted"));
            QCOMPARE(e.param(id).value(QStringLiteral("message")).toString(), QStringLiteral("Unknown — the engine restarted"));
        }
        QCOMPARE(num(e, QStringLiteral("reverb.wet")), 0.0);
        QCOMPARE(num(e, QStringLiteral("surround.width")), 1.0);
        QCOMPARE(num(e, QStringLiteral("clarity.intensity")), 0.0);
        QCOMPARE(num(e, QStringLiteral("reverb.dry")), 0.5);   // the new engine's actual values
        QCOMPARE(num(e, QStringLiteral("limiter.release_ms")), 300.0);
        for (const QString& st : seenStates)
            QVERIFY2(!st.endsWith(QStringLiteral("=applied")) && !st.endsWith(QStringLiteral("=pending")),
                     qPrintable(st));

        // Control case: the same process comes back - tickets are recovered.
        {
            Other other(s);
            QVERIFY(other.call(QStringLiteral("sim_suspend")).ok);
        }
        e.setValue(QStringLiteral("reverb.wet"), 0.2);
        QVERIFY(waitUi(e, QStringLiteral("reverb.wet"), QStringLiteral("pending")));
        const QList<quint64> held = e.trackedTickets();
        QCOMPARE(held.size(), 1);
        proxy.stopAccepting();
        proxy.dropAll();
        QTRY_VERIFY(!e.connected());
        {
            Other other(s);
            QVERIFY(other.call(QStringLiteral("sim_resume")).ok);
        }
        e.monitorClient().clearSentLog();
        QVERIFY(proxy.listen());
        QVERIFY(waitConnected(e, 8000));
        QVERIFY(waitUi(e, QStringLiteral("reverb.wet"), QStringLiteral("applied")));
        bool polled = false;
        for (const auto& x : e.monitorClient().sentLog())
            polled = polled || (x.cmd == QStringLiteral("get_ticket")
                                && static_cast<quint64>(x.args.value(QStringLiteral("ticket")).toInteger()) == held.first());
        QVERIFY(polled);
        QCOMPARE(engineNum(e, QStringLiteral("reverb.wet")), 0.2);
    }

    // 10b. Uncertain outcomes: never resent, no ticket invented.
    void uncertainOutcome_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("a accepted, response lost") << QStringLiteral("a");
        QTest::newRow("b dropped before forwarding") << QStringLiteral("b");
        QTest::newRow("c engine restarted meanwhile") << QStringLiteral("c");
        QTest::newRow("d preset, response lost") << QStringLiteral("d");
        QTest::newRow("e saved preset (load_config), response lost") << QStringLiteral("e");
    }

    void uncertainOutcome()
    {
        QFETCH(QString, mode);
        const QString s = sock();
        const QString px = sock();
        auto sim = std::make_unique<Sim>(s);
        QVERIFY(sim->start());
        DropProxy proxy(px, s);
        QVERIFY(proxy.listen());
        EngineControl e(fast());
        e.setSocketPath(px);
        QVERIFY(waitConnected(e));
        auto other = std::make_unique<Other>(s);
        const qint64 issued0 = other->issued();
        const QString c = QStringLiteral("limiter.ceiling_db");
        const double initial = engineNum(e, c);   // the neutral preset's
        QVERIFY(initial != -8.0);
        QStringList seen;
        connect(&e, &EngineControl::paramStateChanged, this, [&](const QString& id, const QString& st) {
            if (id == c)
                seen << st;
        });
        const bool preset = mode == QStringLiteral("d");
        const bool custom = mode == QStringLiteral("e");
        QTemporaryDir presetDir;
        std::unique_ptr<PresetManager> presets;
        QString customId;
        if (custom) {
            // A saved preset that differs from neutral only in a live value.
            presets = std::make_unique<PresetManager>(presetDir.filePath(QStringLiteral("presets")));
            e.setPresetManager(presets.get());
            QVariantMap v;
            for (const QString& id : e.parameterIds())
                v.insert(id, e.param(id).value(QStringLiteral("engineValue")));
            v.insert(c, -8.0);
            customId = presets->createPreset(QStringLiteral("Lost"), {}, v).value(QStringLiteral("id")).toString();
            QVERIFY(!customId.isEmpty());
        }
        proxy.arm(mode == QStringLiteral("b") ? DropProxy::Arm::BeforeForward : DropProxy::Arm::AfterResponse,
                  preset ? QStringLiteral("load_preset")
                  : custom ? QStringLiteral("load_config") : QStringLiteral("set_parameters"));
        proxy.stopAccepting();   // reconnect only when the test allows it
        if (custom) {
            QVERIFY(e.loadCustom(customId).value(QStringLiteral("ok")).toBool());
        } else if (preset) {
            // neutral -> demo needs a reconfiguration: confirm first.
            QSignalSpy asked(&e, &EngineControl::confirmationRequested);
            proxy.arm(DropProxy::Arm::None, {});
            QVERIFY(e.loadPreset(QStringLiteral("demo")));
            QTRY_COMPARE(asked.size(), 1);
            proxy.arm(DropProxy::Arm::AfterResponse, QStringLiteral("load_preset"));
            e.confirm();
        } else {
            e.setValue(c, -8.0);
        }
        QTRY_VERIFY(proxy.fired);
        QTRY_VERIFY(!e.connected());
        if (mode != QStringLiteral("b"))
            QTRY_VERIFY(proxy.upstreamAnswered);
        QCOMPARE(ui(e, c), QStringLiteral("uncertain"));
        QCOMPARE(e.param(c).value(QStringLiteral("message")).toString(), QStringLiteral("Outcome unknown — reconnecting…"));
        QVERIFY(e.trackedTickets().isEmpty());   // no ticket invented
        if (mode == QStringLiteral("c")) {
            other.reset();
            sim->kill();
            sim = std::make_unique<Sim>(s);
            QVERIFY(sim->start());
            other = std::make_unique<Other>(s);
        }
        const int mutationsBefore = proxy.forwarded(QStringLiteral("set_parameters"))
                                    + proxy.forwarded(QStringLiteral("load_preset"))
                                    + proxy.forwarded(QStringLiteral("load_config"));
        e.monitorClient().clearSentLog();
        QVERIFY(proxy.listen());
        QVERIFY(waitConnected(e, 8000));
        QTest::qWait(3000);
        // Never resent.
        QCOMPARE(proxy.forwarded(QStringLiteral("set_parameters")) + proxy.forwarded(QStringLiteral("load_preset"))
                     + proxy.forwarded(QStringLiteral("load_config")),
                 mutationsBefore);
        QCOMPARE(countSent(e.monitorClient(), QStringLiteral("get_ticket")), 0);
        QVERIFY(!seen.contains(QStringLiteral("applied")));
        if (mode == QStringLiteral("c")) {
            QCOMPARE(ui(e, c), QStringLiteral("restarted"));
            QCOMPARE(other->issued(), 0);   // nothing replayed onto the new engine
            QCOMPARE(num(e, c), initial);
            return;
        }
        QCOMPARE(ui(e, c), QStringLiteral("uncertain"));
        QCOMPARE(e.param(c).value(QStringLiteral("message")).toString(), QStringLiteral("Outcome unknown — engine state refreshed"));
        const qint64 issued = other->issued();
        if (mode == QStringLiteral("b")) {
            QCOMPARE(issued, issued0);
            QCOMPARE(num(e, c), initial);   // unchanged engine value
        } else if (mode == QStringLiteral("a")) {
            QCOMPARE(issued, issued0 + 1);   // exactly one request reached the engine
            QCOMPARE(num(e, c), -8.0);       // the engine's actual value
            // A new edit clears the marker; normal handling resumes.
            e.setValue(c, -9.0);
            QVERIFY(waitUi(e, c, QStringLiteral("applied")));
            QCOMPARE(other->issued(), issued0 + 2);
        } else if (preset) {   // d
            QCOMPARE(issued, issued0 + 1);
            QTRY_COMPARE(e.preset(), QStringLiteral("demo"));   // from get_status
            QVERIFY(!e.notice().contains(QStringLiteral("loaded")));
        } else {   // e: the engine's identity, from get_status, not assumed
            QCOMPARE(issued, issued0 + 1);
            QCOMPARE(num(e, c), -8.0);
            QTRY_COMPARE(e.presetId(), customId);
            QCOMPARE(e.presetSource(), QStringLiteral("custom"));
            QVERIFY(!e.notice().contains(QStringLiteral("loaded")));
        }
    }

    // 11. Local validation: nothing sent; engine errors shown verbatim.
    void validation()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        e.controlClient().clearSentLog();
        const QString taps = QStringLiteral("equalizer.tap_count");
        QVERIFY(e.setValue(taps, 1024).contains(QStringLiteral("odd")));
        QVERIFY(!e.setValue(taps, 1023.5).isEmpty());
        QVERIFY(!e.setValue(taps, 9001).isEmpty());
        QVERIFY(!e.setValue(QStringLiteral("limiter.ceiling_db"), 1.0).isEmpty());
        QVERIFY(!e.setValue(QStringLiteral("limiter.ceiling_db"), std::numeric_limits<double>::quiet_NaN()).isEmpty());
        QVERIFY(!e.setValue(QStringLiteral("equalizer.bands"), oneBand(30000, 0, 1)).isEmpty());   // >= Nyquist
        QCOMPARE(ui(e, QStringLiteral("limiter.ceiling_db")), QStringLiteral("invalid"));
        QTest::qWait(300);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("set_parameters")), 0);
        // Accepted locally, refused by the engine (combined gain > 30 dB).
        QVariantList two = oneBand(1000, 20, 1) + oneBand(1000, 20, 1);
        QCOMPARE(e.setValue(QStringLiteral("equalizer.bands"), two), QString());
        QVERIFY(waitUi(e, QStringLiteral("equalizer.bands"), QStringLiteral("rejected")));
        Other other(s);
        const RuntimeResponse direct = other.call(
            QStringLiteral("set_parameters"),
            {{QStringLiteral("changes"),
              QJsonArray{QJsonObject{{QStringLiteral("param"), QStringLiteral("equalizer.bands")},
                                     {QStringLiteral("value"), QJsonValue::fromVariant(two)}}}}});
        QVERIFY(!direct.ok);
        QCOMPARE(e.param(QStringLiteral("equalizer.bands")).value(QStringLiteral("message")).toString(),
                 QStringLiteral("%1 (%2)").arg(direct.message, direct.code));
    }

    // 11a. The local verdict from metadata equals the engine's verdict.
    void metadataMatchesEngine()
    {
        const QString s = sock();
        Sim sim(s, {QStringLiteral("--rate"), QStringLiteral("44100")});
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        QCOMPARE(e.sampleRate(), 44100);
        Other other(s);
        int probes = 0;
        int mismatches = 0;
        for (const QString& id : e.parameterIds()) {
            const QVariantMap m = e.param(id);
            QList<QJsonValue> values;
            if (m.value(QStringLiteral("type")).toString() == QStringLiteral("bands")) {
                const int maxBands = m.value(QStringLiteral("max_bands")).toInt();
                const double nyq = 0.5 * e.sampleRate();
                auto band = [](double f, double g, double w) {
                    return QJsonObject{{QStringLiteral("frequency_hz"), f}, {QStringLiteral("gain_db"), g},
                                       {QStringLiteral("bandwidth_octaves"), w}};
                };
                QJsonArray full;
                for (int i = 0; i < maxBands; ++i)
                    full.append(band(100.0 + 300.0 * i, 0.5, 1));
                QJsonArray over = full;
                over.append(band(50, 0, 1));
                values << QJsonValue(QJsonArray{}) << QJsonValue(full) << QJsonValue(over);
                for (double f : {0.0, 0.001, nyq - 1, nyq, nyq + 1})
                    values << QJsonValue(QJsonArray{band(f, 1, 1)});
                for (double g : {-24.0, -24.001, 24.0, 24.001})
                    values << QJsonValue(QJsonArray{band(1000, g, 1)});
                for (double w : {0.05, 0.049, 6.0, 6.01})
                    values << QJsonValue(QJsonArray{band(1000, 1, w)});
                values << QJsonValue(QJsonArray{QJsonObject{{QStringLiteral("frequency_hz"), 1000}}});
            } else if (m.value(QStringLiteral("type")).toString() == QStringLiteral("boolean")) {
                // v1.1 switches: JSON booleans only.
                values << QJsonValue(true) << QJsonValue(false) << QJsonValue(true) << QJsonValue(1.0)
                       << QJsonValue(0.0) << QJsonValue(QStringLiteral("on"));
            } else {
                const double lo = m.value(QStringLiteral("min")).toDouble();
                const double hi = m.value(QStringLiteral("max")).toDouble();
                const double d = (hi - lo) * 1e-3;
                for (double v : {lo, hi, lo - d, hi + d, 0.5 * (lo + hi), lo + 0.25 * (hi - lo)})
                    values << QJsonValue(v);
                if (m.value(QStringLiteral("type")).toString() == QStringLiteral("integer")) {
                    values << QJsonValue(std::floor(0.5 * (lo + hi)) + 0.5) << QJsonValue(lo + 1) << QJsonValue(lo + 2)
                           << QJsonValue(hi - 1);
                }
                if (m.contains(QStringLiteral("max_exclusive_rate_fraction"))) {
                    const double lim = m.value(QStringLiteral("max_exclusive_rate_fraction")).toDouble() * e.sampleRate();
                    values << QJsonValue(lim - 1) << QJsonValue(lim) << QJsonValue(lim + 1);
                }
                values << QJsonValue(QStringLiteral("NaN")) << QJsonValue(QStringLiteral("Infinity"));
            }
            for (const QJsonValue& v : values) {
                const bool local = e.validate(id, v.toVariant()).isEmpty()
                                   && !(v.isString());   // a string is never a valid number
                RuntimeResponse r;
                for (int attempt = 0; attempt < 50; ++attempt) {
                    r = other.set(id, v, true);
                    if (r.code != QStringLiteral("reconfigure_in_progress") && r.code != QStringLiteral("busy"))
                        break;
                    QTest::qWait(20);
                }
                ++probes;
                if (local != r.ok) {
                    ++mismatches;
                    qWarning("mismatch %s = %s: local %d, engine %s %s", qPrintable(id),
                             qPrintable(QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact))),
                             local, r.ok ? "ok" : qPrintable(r.code), qPrintable(r.message));
                }
            }
        }
        qInfo("metadata probes: %d, mismatches: %d", probes, mismatches);
        QVERIFY(probes > 150);
        QCOMPARE(mismatches, 0);
    }

    // 11a (cont.): unknown metadata disables the local check; the engine decides.
    void unknownMetadataLeftToEngine()
    {
        const QString path = sock();
        QLocalServer server;
        QLocalServer::removeServer(path);
        QVERIFY(server.listen(path));
        int sets = 0;
        QHash<QLocalSocket*, QByteArray> bufs;
        connect(&server, &QLocalServer::newConnection, this, [&] {
            while (QLocalSocket* so = server.nextPendingConnection()) {
                connect(so, &QLocalSocket::readyRead, this, [&, so] {
                    bufs[so] += so->readAll();
                    qsizetype nl;
                    while ((nl = bufs[so].indexOf('\n')) >= 0) {
                        const QJsonObject req = QJsonDocument::fromJson(bufs[so].left(nl)).object();
                        bufs[so].remove(0, nl + 1);
                        const QString cmd = req.value(QStringLiteral("cmd")).toString();
                        QJsonObject result;
                        if (cmd == QStringLiteral("hello"))
                            result = {{QStringLiteral("protocol"), 1}, {QStringLiteral("instance_id"), QStringLiteral("x")}};
                        else if (cmd == QStringLiteral("get_status"))
                            result = {{QStringLiteral("state"), QStringLiteral("processing")},
                                      {QStringLiteral("sample_rate"), 48000}, {QStringLiteral("preset"), QStringLiteral("neutral")}};
                        else if (cmd == QStringLiteral("get_parameters"))
                            result = {{QStringLiteral("preset"), QStringLiteral("neutral")},
                                      {QStringLiteral("parameters"),
                                       QJsonArray{QJsonObject{{QStringLiteral("id"), QStringLiteral("x.taps")},
                                                              {QStringLiteral("type"), QStringLiteral("integer")},
                                                              {QStringLiteral("min"), 1}, {QStringLiteral("max"), 99},
                                                              {QStringLiteral("parity"), QStringLiteral("prime")},
                                                              {QStringLiteral("class"), QStringLiteral("live")},
                                                              {QStringLiteral("value"), 7},
                                                              {QStringLiteral("state"), QStringLiteral("applied")}}}}};
                        else if (cmd == QStringLiteral("set_parameters")) {
                            ++sets;
                            result = {{QStringLiteral("ticket"), sets}, {QStringLiteral("state"), QStringLiteral("applied")},
                                      {QStringLiteral("values"), QJsonObject{{QStringLiteral("x.taps"), 8}}}};
                        }
                        const QJsonObject resp{{QStringLiteral("v"), 1}, {QStringLiteral("id"), req.value(QStringLiteral("id"))},
                                               {QStringLiteral("ok"), true}, {QStringLiteral("result"), result}};
                        so->write(QJsonDocument(resp).toJson(QJsonDocument::Compact) + '\n');
                    }
                });
            }
        });
        EngineControl e(fast());
        e.setSocketPath(path);
        QVERIFY(waitConnected(e));
        QCOMPARE(e.validate(QStringLiteral("x.taps"), 8), QString());   // no guess about "prime"
        QCOMPARE(e.setValue(QStringLiteral("x.taps"), 8), QString());
        QTRY_COMPARE(sets, 1);
        QVERIFY(waitUi(e, QStringLiteral("x.taps"), QStringLiteral("applied")));
        // The whole entry is left to the engine (no partial guessing).
        QCOMPARE(e.setValue(QStringLiteral("x.taps"), 9), QString());
        QTRY_COMPARE(sets, 2);
    }

    // 12. Polling budget.
    void pollingBudget()
    {
        const QString s = sock();
        Sim sim(s);
        QVERIFY(sim.start());
        EngineControl e(fast());
        e.setSocketPath(s);
        QVERIFY(waitConnected(e));
        QTest::qWait(500);
        e.monitorClient().clearSentLog();
        QTest::qWait(10000);
        const int status = countSent(e.monitorClient(), QStringLiteral("get_status"));
        const int params = countSent(e.monitorClient(), QStringLiteral("get_parameters"));
        qInfo("idle 10 s: %d get_status, %d get_parameters", status, params);
        QVERIFY(status <= 12 && status >= 8);
        QCOMPARE(params, 0);
        e.setMeterActive(true);
        QTest::qWait(1200);
        e.monitorClient().clearSentLog();
        QTest::qWait(3000);
        const double hz = countSent(e.monitorClient(), QStringLiteral("get_status")) / 3.0;
        qInfo("meter active: %.1f Hz", hz);
        QVERIFY(hz >= 9 && hz <= 11);
    }
};

QTEST_GUILESS_MAIN(EngineControlTest)
#include "engine_control_test.moc"
