// SPDX-License-Identifier: GPL-3.0-or-later
// Qt Test suite for the GUI controller (Milestone 14).
//
// A stateful fake `ciayn-routing` shell script in a temporary directory
// stands in for the real helper, so no real routing is ever touched. It logs
// every invocation (one line of arguments) and keeps "running"/"bypassed"
// state in files, like the real service would.

#include "app_settings.h"
#include "ciayn_controller.h"
#include "status_parser.h"

#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

using ciayn::gui::AppSettings;
using ciayn::gui::CiaynController;
using ciayn::gui::parseStatus;

namespace {

// Fake helper. Placeholders: @DIR@ (state directory). Behaviour switches are
// files in @DIR@: fail-enable, crash-enable, slow-status, slow-enable,
// garbage-status, no-pipewire.
const char* kFakeHelper = R"SH(#!/bin/sh
D="@DIR@"
printf '%s\n' "$*" >> "$D/log"
while [ "$1" = "--binary" ]; do shift 2; done
cmd="$1"
case "$cmd" in
status)
    echo "status-start" >> "$D/events"
    [ -f "$D/slow-status" ] && sleep 0.6
    if [ -f "$D/garbage-status" ]; then echo "this is not json"; echo "status-end" >> "$D/events"; exit 0; fi
    if [ -f "$D/no-pipewire" ]; then
        echo '{"pipewire": "unavailable", "error": "pw-dump failed: is PipeWire running?", "running": false, "bypassed": false, "outputs": []}'
        echo "status-end" >> "$D/events"
        exit 3
    fi
    R=false; P=null; B=false
    [ -f "$D/running" ] && R=true && P=$(cat "$D/running")
    [ -f "$D/bypassed" ] && B=true
    printf '{"pipewire": "connected", "running": %s, "bypassed": %s, "healthy": true, "issues": [], "recovery": [], "streams_into_ciayn": [], "running_preset": %s, "sample_rate": 48000, "sample_rate_source": "graph-clock", "graph_quantum": 1024, "latency_samples": 751, "default_sink": "spk", "current_output": {"id": 7, "name": "spk", "description": "Speakers", "is_default": true}, "outputs": [{"id": 7, "name": "spk", "description": "Speakers", "is_default": true}, {"id": 9, "name": "hp", "description": "Headphones", "is_default": false}]}\n' "$R" "$B" "$P"
    echo "status-end" >> "$D/events"
    ;;
enable)
    [ -f "$D/slow-enable" ] && sleep 5
    [ -f "$D/crash-enable" ] && kill -SEGV $$
    if [ -f "$D/fail-enable" ]; then echo "boom: unit ciayn-audio-routing failed" >&2; exit 1; fi
    printf '"%s"\n' "$3" > "$D/running"
    echo "CiAYN routing enabled (until disabled or logout)."
    ;;
disable)
    rm -f "$D/running" "$D/bypassed"
    echo "CiAYN routing disabled."
    ;;
bypass)
    if [ "$2" = on ]; then touch "$D/bypassed"; else rm -f "$D/bypassed"; fi
    echo "bypass $2"
    ;;
restart)
    printf '"%s"\n' "$3" > "$D/running"
    rm -f "$D/bypassed"
    echo "CiAYN routing restarted with preset $3."
    ;;
preset-info)
    printf '{"preset": "%s", "sample_rate": 48000, "latency_samples": 751, "effects": {"limiter": {"active": true, "ceiling_db": -1}}}\n' "$3"
    ;;
*)
    echo "unknown command" >&2
    exit 2
    ;;
esac
)SH";

// (No backslash-escaped quotes in these raw strings: moc's lexer misreads them.)
// M19 fake helper: reports "safety" (file @DIR@/safety, default off), the
// gate guard (@DIR@/guard = installed), a failure (@DIR@/failure: step) and
// held streams (@DIR@/held). Commands change these like the real helper.
const char* kFakeHelperM19 = R"SH(#!/bin/sh
D="@DIR@"
printf '%s\n' "$*" >> "$D/log"
while [ "$1" = "--binary" ] || [ "$1" = "--test-units" ] || [ "$1" = "--test-runtime" ]; do shift 2; done
cmd="$1"
S=off; [ -f "$D/safety" ] && S=$(cat "$D/safety")
G=false; [ -f "$D/guard" ] && G=true
case "$cmd" in
status)
    F=null; [ -f "$D/failure" ] && F=$(printf '{"step": "%s", "detail": "the engine did not become ready"}' "$(cat "$D/failure")")
    H="[]"; [ -f "$D/held" ] && H='[{"stream": "player", "id": 51, "target": "hdmi"}]'
    R=false; case "$S" in processing|ready-idle|bypassed|starting) R=true ;; esac
    B=false; [ "$S" = bypassed ] && B=true
    M=null; [ "$S" != off ] && M='"session"'
    printf '{"pipewire": "connected", "running": %s, "bypassed": %s, "healthy": true, "issues": [], "recovery": [], "streams_into_ciayn": [], "running_preset": null, "sample_rate": 48000, "outputs": [], "safety": "%s", "failure": %s, "routing_mode": %s, "guard": {"installed": %s, "version_ok": %s, "effective": %s}, "held_streams": %s}\n' "$R" "$B" "$S" "$F" "$M" "$G" "$G" "$R" "$H"
    ;;
enable|retry)
    if [ -f "$D/fail-enable" ]; then echo failed > "$D/safety"; echo E4 > "$D/failure"; echo "CiAYN routing failed at E4" >&2; exit 1; fi
    echo processing > "$D/safety"; rm -f "$D/failure"
    echo "CiAYN routing enabled."
    ;;
disable)
    rm -f "$D/safety" "$D/failure"
    echo "CiAYN routing disabled."
    ;;
guard)
    touch "$D/guard"
    echo "gate guard installed"
    ;;
preset-info)
    printf '{"preset": "neutral", "sample_rate": 48000, "effects": {}}\n'
    ;;
*)
    echo "unknown command" >&2
    exit 2
    ;;
esac
)SH";

class Fixture {
public:
    explicit Fixture(const char* helper = kFakeHelper)
    {
        QString script = QString::fromLatin1(helper);
        script.replace(QStringLiteral("@DIR@"), dir.path());
        QFile f(helperPath());
        if (f.open(QIODevice::WriteOnly)) {
            f.write(script.toUtf8());
            f.close();
        }
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }

    QString helperPath() const { return dir.filePath(QStringLiteral("ciayn-routing")); }
    QString path(const QString& name) const { return dir.filePath(name); }
    void flag(const QString& name) const
    {
        QFile f(path(name));
        if (f.open(QIODevice::WriteOnly))
            f.close();
    }
    void unflag(const QString& name) const { QFile::remove(path(name)); }
    QStringList lines(const QString& name) const
    {
        QFile f(path(name));
        if (!f.open(QIODevice::ReadOnly))
            return {};
        return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    }
    QStringList commands() const
    {
        QStringList out;
        for (const QString& l : lines(QStringLiteral("log")))
            if (!l.contains(QStringLiteral("status")) && !l.contains(QStringLiteral("preset-info")))
                out << l;
        return out;
    }

    CiaynController::Config config() const
    {
        CiaynController::Config c;
        c.helperPath = helperPath();
        c.audioBinaryPath = QStringLiteral("/opt/ciayn/ciayn-audio");
        c.autoPoll = false;
        c.statusTimeoutMs = 4000;
        c.commandTimeoutMs = 4000;
        return c;
    }

    QTemporaryDir dir;
};

bool waitStatus(CiaynController& c, int timeout = 5000)
{
    QSignalSpy spy(&c, &CiaynController::statusReceived);
    c.refresh();
    return spy.wait(timeout) || spy.count() > 0;
}

bool waitCommand(CiaynController& c, QString* name = nullptr, bool* ok = nullptr,
                 int timeout = 8000)
{
    QSignalSpy spy(&c, &CiaynController::commandFinished);
    if (!spy.wait(timeout))
        return false;
    if (name)
        *name = spy.first().at(0).toString();
    if (ok)
        *ok = spy.first().at(1).toBool();
    return true;
}

} // namespace

class ControllerTest : public QObject {
    Q_OBJECT

private slots:
    // ------------------------------------------------------------ parsing
    void parsesRunningStatus()
    {
        const auto s = parseStatus(R"({"pipewire": "connected", "running": true, "bypassed": true,
            "healthy": false, "issues": ["duplicate path: x"], "recovery": [],
            "streams_into_ciayn": ["firefox"], "ciayn_output_to": ["alsa"],
            "running_preset": "demo", "sample_rate": 44100,
            "sample_rate_source": "ciayn-output-format", "graph_quantum": 512, "latency_samples": 751,
            "current_output": {"id": 3, "name": "alsa", "description": "Speakers", "is_default": true},
            "outputs": [{"id": 3, "name": "alsa", "description": "Speakers", "is_default": true}],
            "transient": "active", "service": {"ActiveState": "inactive"}, "installed": false})");
        QVERIFY(s.valid);
        QVERIFY(s.pipewireAvailable);
        QVERIFY(s.running);
        QVERIFY(s.bypassed);
        QVERIFY(!s.healthy);
        QCOMPARE(s.issues, QStringList{QStringLiteral("duplicate path: x")});
        QCOMPARE(s.streamsIntoCiayn, QStringList{QStringLiteral("firefox")});
        QCOMPARE(s.outputTo, QStringList{QStringLiteral("alsa")});
        QCOMPARE(s.runningPreset, QStringLiteral("demo"));
        QCOMPARE(s.sampleRate, 44100);
        QCOMPARE(s.sampleRateSource, QStringLiteral("ciayn-output-format"));
        QCOMPARE(s.graphQuantum, 512);
        QCOMPARE(s.latencySamples, 751);
        QVERIFY(s.hasCurrentOutput);
        QCOMPARE(s.currentOutput.description, QStringLiteral("Speakers"));
        QCOMPARE(s.outputs.size(), 1);
        QCOMPARE(s.transientState, QStringLiteral("active"));
        QCOMPARE(s.serviceState, QStringLiteral("inactive"));
    }

    void parsesStoppedStatusWithoutInventingValues()
    {
        // Not running: a stale latency or preset in the JSON is not shown.
        const auto s = parseStatus(R"({"running": false, "latency_samples": 751,
            "running_preset": "demo", "sample_rate": null, "outputs": []})");
        QVERIFY(s.valid);
        QVERIFY(s.pipewireAvailable);   // older helper without "pipewire": implied
        QVERIFY(!s.running);
        QCOMPARE(s.latencySamples, -1);
        QVERIFY(s.runningPreset.isEmpty());
        QCOMPARE(s.sampleRate, 0);
        QVERIFY(!s.hasCurrentOutput);
    }

    void parsesPipeWireUnavailable()
    {
        const auto s = parseStatus(R"({"pipewire": "unavailable", "error": "pw-dump failed",
            "running": false, "outputs": []})");
        QVERIFY(s.valid);
        QVERIFY(!s.pipewireAvailable);
        QCOMPARE(s.pipewireError, QStringLiteral("pw-dump failed"));
    }

    void rejectsMalformedStatus()
    {
        QVERIFY(!parseStatus("not json").valid);
        QVERIFY(parseStatus("not json").parseError.contains(QStringLiteral("invalid status JSON")));
        QVERIFY(!parseStatus("[1, 2]").valid);
        QVERIFY(!parseStatus(R"({"pipewire": "connected"})").valid);   // no "running"
    }

    // ------------------------------------------------------------ arguments
    void buildsArgumentsWithoutShell()
    {
        Fixture fx;
        auto cfg = fx.config();
        CiaynController c(cfg);
        const QStringList bin{QStringLiteral("--binary"), QStringLiteral("/opt/ciayn/ciayn-audio")};
        QCOMPARE(c.statusArguments(), (QStringList{QStringLiteral("status"), QStringLiteral("--json")}));
        QCOMPARE(c.enableArguments(QStringLiteral("demo")),
                 (bin + QStringList{QStringLiteral("enable"), QStringLiteral("--preset"), QStringLiteral("demo")}));
        QCOMPARE(c.disableArguments(), QStringList{QStringLiteral("disable")});
        QCOMPARE(c.bypassArguments(true), (QStringList{QStringLiteral("bypass"), QStringLiteral("on")}));
        QCOMPARE(c.bypassArguments(false), (QStringList{QStringLiteral("bypass"), QStringLiteral("off")}));
        QCOMPARE(c.restartArguments(QStringLiteral("neutral")),
                 (bin + QStringList{QStringLiteral("restart"), QStringLiteral("--preset"), QStringLiteral("neutral")}));
        QCOMPARE(c.presetInfoArguments(QStringLiteral("demo"), 44100),
                 (bin + QStringList{QStringLiteral("preset-info"), QStringLiteral("--preset"),
                                    QStringLiteral("demo"), QStringLiteral("--rate"), QStringLiteral("44100")}));

        // Paths with spaces or shell metacharacters stay single arguments.
        cfg.audioBinaryPath = QStringLiteral("/tmp/a b;rm -rf x/ciayn-audio");
        cfg.helperTestArgs = {QStringLiteral("--test-units"), QStringLiteral("ciayn-test-A"),
                              QStringLiteral("--test-runtime"), QStringLiteral("/tmp/rt")};
        CiaynController c2(cfg);
        const QStringList t = cfg.helperTestArgs;
        QCOMPARE(c2.enableArguments(QStringLiteral("neutral")),
                 (t + QStringList{QStringLiteral("--binary"), cfg.audioBinaryPath, QStringLiteral("enable"),
                                  QStringLiteral("--preset"), QStringLiteral("neutral")}));
        // M19: the test-stack options go before every command, status included.
        QCOMPARE(c2.statusArguments(), (t + QStringList{QStringLiteral("status"), QStringLiteral("--json")}));
        QCOMPARE(c2.disableArguments(), (t + QStringList{QStringLiteral("disable")}));
        QCOMPARE(c2.bypassArguments(true), (t + QStringList{QStringLiteral("bypass"), QStringLiteral("on")}));
        QCOMPARE(c2.retryArguments(), (t + QStringList{QStringLiteral("--binary"), cfg.audioBinaryPath,
                                                       QStringLiteral("retry")}));
        QCOMPARE(c2.guardInstallArguments(), (t + QStringList{QStringLiteral("guard"), QStringLiteral("install")}));
    }

    // ------------------------------------------------------------ polling
    void statusRequestsNeverOverlap()
    {
        Fixture fx;
        fx.flag(QStringLiteral("slow-status"));
        CiaynController c(fx.config());
        QSignalSpy spy(&c, &CiaynController::statusReceived);
        for (int i = 0; i < 5; ++i)
            c.refresh();   // one runs, the rest collapse into one queued refresh
        QCOMPARE(c.statusProcess().startCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 2, 6000);
        QTest::qWait(300);
        QCOMPARE(c.statusProcess().startCount(), 2);
        const QStringList ev = fx.lines(QStringLiteral("events"));
        QCOMPARE(ev, (QStringList{QStringLiteral("status-start"), QStringLiteral("status-end"),
                                  QStringLiteral("status-start"), QStringLiteral("status-end")}));
    }

    void reportsStatusState()
    {
        Fixture fx;
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        QVERIFY(c.hasStatus());
        QCOMPARE(c.pipewireState(), CiaynController::PipeWireConnected);
        QCOMPARE(c.routingState(), CiaynController::RoutingOff);
        QCOMPARE(c.currentOutput().value(QStringLiteral("description")).toString(), QStringLiteral("Speakers"));
        QCOMPARE(c.outputs().size(), 2);
        QCOMPARE(c.sampleRate(), 48000);
        QCOMPARE(c.latencySamples(), -1);   // not running: no reported latency
        QVERIFY(fx.commands().isEmpty());   // nothing is started automatically
    }

    // ------------------------------------------------------------ commands
    void enableBypassDisableInvokeTheHelper()
    {
        Fixture fx;
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));

        QSignalSpy states(&c, &CiaynController::statusChanged);
        c.enableRouting();
        QVERIFY(c.busy());
        QCOMPARE(c.routingState(), CiaynController::RoutingStarting);
        QString name;
        bool ok = false;
        QVERIFY(waitCommand(c, &name, &ok));
        QCOMPARE(name, QStringLiteral("enable"));
        QVERIFY(ok);
        QTRY_VERIFY_WITH_TIMEOUT(c.routingRunning(), 5000);
        QCOMPARE(c.routingState(), CiaynController::RoutingActive);
        QCOMPARE(c.runningPreset(), QStringLiteral("neutral"));
        QCOMPARE(c.latencySamples(), 751);
        QVERIFY(qAbs(c.latencyMs() - 15.645833) < 1e-3);

        c.setBypass(true);
        QVERIFY(waitCommand(c, &name, &ok));
        QVERIFY(ok);
        QTRY_VERIFY_WITH_TIMEOUT(c.bypassed(), 5000);
        QCOMPARE(c.routingState(), CiaynController::RoutingBypassed);
        c.setBypass(false);
        QVERIFY(waitCommand(c));
        QTRY_VERIFY_WITH_TIMEOUT(!c.bypassed(), 5000);

        c.disableRouting();
        QCOMPARE(c.routingState(), CiaynController::RoutingStopping);
        QVERIFY(waitCommand(c, &name, &ok));
        QCOMPARE(name, QStringLiteral("disable"));
        QTRY_COMPARE_WITH_TIMEOUT(c.routingState(), CiaynController::RoutingOff, 5000);

        QCOMPARE(fx.commands(),
                 (QStringList{QStringLiteral("--binary /opt/ciayn/ciayn-audio enable --preset neutral"),
                              QStringLiteral("bypass on"), QStringLiteral("bypass off"),
                              QStringLiteral("disable")}));
        QVERIFY(c.lastError().isEmpty());
    }

    void commandsDoNotOverlap()
    {
        Fixture fx;
        fx.flag(QStringLiteral("slow-enable"));
        auto cfg = fx.config();
        cfg.commandTimeoutMs = 8000;
        CiaynController c(cfg);
        QVERIFY(waitStatus(c));
        c.enableRouting();
        c.disableRouting();   // refused while enable runs
        QVERIFY(c.lastError().contains(QStringLiteral("still running")));
        QCOMPARE(c.commandProcess().startCount(), 1);
    }

    void bypassNeedsRunningRouting()
    {
        Fixture fx;
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        c.setBypass(true);
        QVERIFY(c.lastError().contains(QStringLiteral("Bypass")));
        QVERIFY(fx.commands().isEmpty());
    }

    // ------------------------------------------------------------ presets
    void presetSwitchWhileRunningNeedsConfirmation()
    {
        Fixture fx;
        QTemporaryDir sdir;
        AppSettings settings(sdir.filePath(QStringLiteral("gui.ini")));
        CiaynController c(fx.config(), &settings);
        QVERIFY(waitStatus(c));
        c.enableRouting();
        QVERIFY(waitCommand(c));
        QTRY_VERIFY_WITH_TIMEOUT(c.routingRunning(), 5000);

        QSignalSpy confirm(&c, &CiaynController::presetConfirmationRequested);
        c.requestPreset(QStringLiteral("demo"));
        QCOMPARE(confirm.count(), 1);
        QCOMPARE(confirm.first().at(0).toString(), QStringLiteral("demo"));
        QCOMPARE(c.pendingPreset(), QStringLiteral("demo"));
        QCOMPARE(c.displayedPreset(), QStringLiteral("neutral"));   // still the running one
        c.cancelPresetChange();
        QVERIFY(c.pendingPreset().isEmpty());
        QCOMPARE(fx.commands().size(), 1);   // only the enable: no restart without confirmation

        c.requestPreset(QStringLiteral("demo"));
        c.confirmPresetChange();
        QCOMPARE(c.routingState(), CiaynController::RoutingRestarting);
        QString name;
        bool ok = false;
        QVERIFY(waitCommand(c, &name, &ok));
        QCOMPARE(name, QStringLiteral("restart"));
        QVERIFY(ok);
        QTRY_COMPARE_WITH_TIMEOUT(c.runningPreset(), QStringLiteral("demo"), 5000);
        QCOMPARE(c.selectedPreset(), QStringLiteral("demo"));
        QCOMPARE(settings.preferredPreset(), QStringLiteral("demo"));
        QVERIFY(c.lastMessage().contains(QStringLiteral("bypass")));
        QCOMPARE(fx.commands().last(),
                 QStringLiteral("--binary /opt/ciayn/ciayn-audio restart --preset demo"));
        QTRY_COMPARE_WITH_TIMEOUT(c.presetInfo().value(QStringLiteral("preset")).toString(),
                                  QStringLiteral("demo"), 5000);
    }

    void presetSelectionWhileStoppedIsImmediate()
    {
        Fixture fx;
        QTemporaryDir sdir;
        AppSettings settings(sdir.filePath(QStringLiteral("gui.ini")));
        CiaynController c(fx.config(), &settings);
        QVERIFY(waitStatus(c));
        QSignalSpy confirm(&c, &CiaynController::presetConfirmationRequested);
        c.requestPreset(QStringLiteral("demo"));
        QCOMPARE(confirm.count(), 0);
        QCOMPARE(c.selectedPreset(), QStringLiteral("demo"));
        QCOMPARE(c.displayedPreset(), QStringLiteral("demo"));
        QCOMPARE(settings.preferredPreset(), QStringLiteral("demo"));
        QTRY_COMPARE_WITH_TIMEOUT(c.presetInfo().value(QStringLiteral("preset")).toString(),
                                  QStringLiteral("demo"), 5000);
        QVERIFY(fx.commands().isEmpty());   // nothing started
        c.requestPreset(QStringLiteral("loud"));
        QVERIFY(c.lastError().contains(QStringLiteral("Unknown preset")));

        c.enableRouting();   // the next enable uses the selected preset
        QVERIFY(waitCommand(c));
        QCOMPARE(fx.commands().first(),
                 QStringLiteral("--binary /opt/ciayn/ciayn-audio enable --preset demo"));
    }

    // ------------------------------------------------------------ failures
    void commandFailureShowsHelperError()
    {
        Fixture fx;
        fx.flag(QStringLiteral("fail-enable"));
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        c.enableRouting();
        bool ok = true;
        QVERIFY(waitCommand(c, nullptr, &ok));
        QVERIFY(!ok);
        QVERIFY2(c.lastError().contains(QStringLiteral("exit code 1"))
                     && c.lastError().contains(QStringLiteral("boom: unit ciayn-audio-routing failed")),
                 qPrintable(c.lastError()));
        QVERIFY(!c.busy());
        QVERIFY(!c.activity().isEmpty());
    }

    void helperCrashIsReported()
    {
        Fixture fx;
        fx.flag(QStringLiteral("crash-enable"));
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        c.enableRouting();
        bool ok = true;
        QVERIFY(waitCommand(c, nullptr, &ok));
        QVERIFY(!ok);
        QVERIFY2(c.lastError().contains(QStringLiteral("crashed")), qPrintable(c.lastError()));
    }

    void helperTimeoutIsReported()
    {
        Fixture fx;
        fx.flag(QStringLiteral("slow-enable"));
        auto cfg = fx.config();
        cfg.commandTimeoutMs = 300;
        CiaynController c(cfg);
        QVERIFY(waitStatus(c));
        QElapsedTimer t;
        t.start();
        c.enableRouting();
        bool ok = true;
        QVERIFY(waitCommand(c, nullptr, &ok, 4000));
        QVERIFY(!ok);
        QVERIFY(t.elapsed() < 3000);
        QVERIFY2(c.lastError().contains(QStringLiteral("time limit")), qPrintable(c.lastError()));
    }

    void missingHelperIsReported()
    {
        Fixture fx;
        auto cfg = fx.config();
        cfg.helperPath = fx.path(QStringLiteral("does-not-exist/ciayn-routing"));
        CiaynController c(cfg);
        QVERIFY(!c.helperAvailable());
        QVERIFY(c.lastError().contains(QStringLiteral("not found")));
        c.refresh();
        c.enableRouting();
        QCOMPARE(c.statusProcess().startCount(), 0);
        QCOMPARE(c.commandProcess().startCount(), 0);
        QCOMPARE(c.routingState(), CiaynController::RoutingUnknown);
    }

    void malformedStatusIsAnError()
    {
        Fixture fx;
        fx.flag(QStringLiteral("garbage-status"));
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        QCOMPARE(c.routingState(), CiaynController::RoutingError);
        QCOMPARE(c.pipewireState(), CiaynController::PipeWireUnknown);
        QVERIFY2(c.lastError().contains(QStringLiteral("invalid status JSON")), qPrintable(c.lastError()));
        fx.unflag(QStringLiteral("garbage-status"));
        QVERIFY(waitStatus(c));
        QCOMPARE(c.routingState(), CiaynController::RoutingOff);
        QVERIFY(c.lastError().isEmpty());   // recovered
    }

    void pipewireUnavailableIsHandled()
    {
        Fixture fx;
        fx.flag(QStringLiteral("no-pipewire"));
        CiaynController c(fx.config());
        QVERIFY(waitStatus(c));
        QCOMPARE(c.pipewireState(), CiaynController::PipeWireUnavailable);
        QCOMPARE(c.routingState(), CiaynController::RoutingUnknown);
        QVERIFY(c.routingStateText().contains(QStringLiteral("PipeWire unavailable")));
        QVERIFY(c.pipewireError().contains(QStringLiteral("pw-dump failed")));
        c.enableRouting();
        QVERIFY(c.lastError().contains(QStringLiteral("PipeWire is not available")));
        QCOMPARE(c.commandProcess().startCount(), 0);
        fx.unflag(QStringLiteral("no-pipewire"));
        QVERIFY(waitStatus(c));
        QCOMPARE(c.pipewireState(), CiaynController::PipeWireConnected);
    }

    void destroyingTheControllerLeavesRoutingRunning()
    {
        Fixture fx;
        {
            CiaynController c(fx.config());
            QVERIFY(waitStatus(c));
            c.enableRouting();
            QVERIFY(waitCommand(c));
        }
        QVERIFY(QFile::exists(fx.path(QStringLiteral("running"))));
        QVERIFY(!fx.commands().contains(QStringLiteral("disable")));
    }

    // ------------------------------------------------------------ settings
    // ------------------------------------------------------------ M19
    void parsesSafetyStatus()
    {
        const auto s = parseStatus(R"({"running": false, "safety": "failed", "routing_mode": "persistent",
            "failure": {"step": "E4", "detail": "engine not ready"},
            "guard": {"installed": true, "version_ok": true, "effective": true},
            "held_streams": [{"stream": "vlc", "id": 77, "target": "alsa_hdmi"}], "outputs": []})");
        QVERIFY(s.valid && s.hasSafety);
        QCOMPARE(s.safety, QStringLiteral("failed"));
        QCOMPARE(s.failureStep, QStringLiteral("E4"));
        QCOMPARE(s.failureDetail, QStringLiteral("engine not ready"));
        QCOMPARE(s.routingMode, QStringLiteral("persistent"));
        QVERIFY(s.guardInstalled && s.guardCurrent);
        QCOMPARE(s.heldStreams, QStringList{QStringLiteral("vlc → alsa_hdmi")});
        QVERIFY(!parseStatus(R"({"running": false})").hasSafety);   // pre-M19 helper
    }

    void safetyStatesMapToRoutingStates()
    {
        Fixture fx(kFakeHelperM19);
        fx.flag(QStringLiteral("guard"));
        CiaynController c(fx.config());
        struct Case {
            const char* safety;
            CiaynController::RoutingState state;
            bool muted, canStart, canRetry, enabled;
        };
        const Case cases[] = {
            {"off", CiaynController::RoutingOff, false, true, false, false},
            {"arming", CiaynController::RoutingSecuring, true, false, false, true},
            {"starting", CiaynController::RoutingStarting, true, false, false, true},
            {"ready-idle", CiaynController::RoutingReadyIdle, true, false, false, true},
            {"processing", CiaynController::RoutingActive, false, false, false, true},
            {"bypassed", CiaynController::RoutingBypassed, false, false, false, true},
            {"failed", CiaynController::RoutingFailed, true, false, true, true},
            {"guard-lost", CiaynController::RoutingGuardLost, true, false, true, true},
        };
        for (const Case& k : cases) {
            QFile f(fx.path(QStringLiteral("safety")));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(k.safety);
            f.close();
            QVERIFY(waitStatus(c));
            QVERIFY2(c.routingState() == k.state, k.safety);
            QVERIFY2(c.muted() == k.muted, k.safety);
            QVERIFY2(c.canStart() == k.canStart, k.safety);
            QVERIFY2(c.canRetry() == k.canRetry, k.safety);
            QVERIFY2(c.routingEnabled() == k.enabled, k.safety);
            // "Processing" is shown for exactly one state.
            QVERIFY2((c.routingStateText() == QStringLiteral("Processing"))
                         == (k.state == CiaynController::RoutingActive), k.safety);
        }
        fx.unflag(QStringLiteral("guard"));
        fx.unflag(QStringLiteral("safety"));
        QVERIFY(waitStatus(c));
        QCOMPARE(c.routingState(), CiaynController::RoutingGuardMissing);
        QVERIFY(c.canStart());
        QVERIFY(fx.commands().isEmpty());   // polling never changes anything
    }

    void firstStartIsConfirmedOnce()
    {
        Fixture fx(kFakeHelperM19);
        fx.flag(QStringLiteral("guard"));
        AppSettings settings(fx.path(QStringLiteral("gui.ini")));
        CiaynController c(fx.config(), &settings);
        QVERIFY(waitStatus(c));
        QSignalSpy ask(&c, &CiaynController::startConfirmationRequested);
        c.enableRouting();
        QCOMPARE(ask.count(), 1);
        QVERIFY(!c.busy());
        QVERIFY(fx.commands().isEmpty());          // nothing started before the confirmation
        c.confirmStart();
        QString name;
        bool ok = false;
        QVERIFY(waitCommand(c, &name, &ok));
        QVERIFY(ok && name == QStringLiteral("enable"));
        QVERIFY(settings.routingIntroAccepted());
        QTRY_COMPARE_WITH_TIMEOUT(c.routingState(), CiaynController::RoutingActive, 5000);
        c.disableRouting();
        QVERIFY(waitCommand(c));
        QTRY_COMPARE_WITH_TIMEOUT(c.routingState(), CiaynController::RoutingOff, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!c.statusProcess().isRunning(), 5000);
        c.enableRouting();                         // asked only once
        QCOMPARE(ask.count(), 1);
        QVERIFY(c.busy());
        QVERIFY(waitCommand(c));
    }

    void missingGuardIsInstalledOnlyOnRequest()
    {
        Fixture fx(kFakeHelperM19);
        AppSettings settings(fx.path(QStringLiteral("gui.ini")));
        CiaynController c(fx.config(), &settings);
        QVERIFY(waitStatus(c));
        QCOMPARE(c.routingState(), CiaynController::RoutingGuardMissing);
        QSignalSpy askGuard(&c, &CiaynController::guardInstallRequested);
        QSignalSpy askStart(&c, &CiaynController::startConfirmationRequested);
        c.enableRouting();
        QCOMPARE(askGuard.count(), 1);
        QVERIFY(fx.commands().isEmpty());          // never installed silently
        c.installGuard();
        QString name;
        QVERIFY(waitCommand(c, &name));
        QCOMPARE(name, QStringLiteral("guard-install"));
        QVERIFY(fx.commands().last().endsWith(QStringLiteral("guard install")));
        QTRY_COMPARE_WITH_TIMEOUT(askStart.count(), 1, 3000);   // then the first-start confirmation
        QVERIFY(!fx.commands().join(QLatin1Char('|')).contains(QStringLiteral("enable")));
    }

    void failedRoutingOffersRetryAndStop()
    {
        Fixture fx(kFakeHelperM19);
        fx.flag(QStringLiteral("guard"));
        fx.flag(QStringLiteral("fail-enable"));
        AppSettings settings(fx.path(QStringLiteral("gui.ini")));
        settings.setRoutingIntroAccepted(true);
        CiaynController c(fx.config(), &settings);
        QVERIFY(waitStatus(c));
        c.enableRouting();
        bool ok = true;
        QVERIFY(waitCommand(c, nullptr, &ok));
        QVERIFY(!ok);
        QTRY_COMPARE_WITH_TIMEOUT(c.routingState(), CiaynController::RoutingFailed, 5000);
        QVERIFY(c.muted() && c.canRetry() && c.routingEnabled() && !c.canStart());
        QVERIFY(c.failureText().startsWith(QStringLiteral("E4")));
        fx.unflag(QStringLiteral("fail-enable"));
        c.retry();
        QString name;
        QVERIFY(waitCommand(c, &name, &ok));
        QVERIFY(ok && name == QStringLiteral("retry"));
        QVERIFY(fx.commands().last().endsWith(QStringLiteral("retry")));
        // (a status request queued before the retry may still report "failed")
        QTRY_COMPARE_WITH_TIMEOUT(c.routingState(), CiaynController::RoutingActive, 5000);
        fx.flag(QStringLiteral("held"));
        QVERIFY(waitStatus(c));
        QCOMPARE(c.heldStreams(), QStringList{QStringLiteral("player → hdmi")});
        QCOMPARE(c.routingState(), CiaynController::RoutingActive);   // held streams never change "processing"
    }

    void settingsPersist()
    {
        QTemporaryDir sdir;
        const QString file = sdir.filePath(QStringLiteral("gui.ini"));
        {
            AppSettings s(file);
            QCOMPARE(s.currentPage(), 0);
            QCOMPARE(s.latencyUnit(), QStringLiteral("ms"));
            QCOMPARE(s.accent(), QStringLiteral("teal"));
            QCOMPARE(s.preferredPreset(), QStringLiteral("neutral"));
            QVERIFY(!s.windowGeometry().isValid());
            QSignalSpy pageSpy(&s, &AppSettings::currentPageChanged);
            s.setCurrentPage(3);
            s.setCurrentPage(3);
            QCOMPARE(pageSpy.count(), 1);
            s.setLatencyUnit(QStringLiteral("samples"));
            s.setLatencyUnit(QStringLiteral("furlongs"));   // rejected
            s.setAccent(QStringLiteral("violet"));
            s.setAccent(QStringLiteral("pink"));            // rejected
            s.setCompact(true);
            s.setPreferredPreset(QStringLiteral("demo"));
            s.setPreferredPreset(QStringLiteral("loud"));   // rejected
            s.setWindowGeometry(QRect(10, 20, 1300, 900));
            s.setWindowMaximized(true);
            s.sync();
        }
        AppSettings s(file);
        QCOMPARE(s.currentPage(), 3);
        QCOMPARE(s.latencyUnit(), QStringLiteral("samples"));
        QCOMPARE(s.accent(), QStringLiteral("violet"));
        QVERIFY(s.compact());
        QCOMPARE(s.preferredPreset(), QStringLiteral("demo"));
        QCOMPARE(s.windowGeometry(), QRect(10, 20, 1300, 900));
        QVERIFY(s.windowMaximized());

        // Only GUI preferences are stored.
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(f.readAll());
        for (const QString& key : {QStringLiteral("alsa"), QStringLiteral("output"), QStringLiteral("pipewire")})
            QVERIFY2(!text.contains(key, Qt::CaseInsensitive), qPrintable(text));
    }

    void controllerUsesStoredPreset()
    {
        Fixture fx;
        QTemporaryDir sdir;
        AppSettings settings(sdir.filePath(QStringLiteral("gui.ini")));
        settings.setPreferredPreset(QStringLiteral("demo"));
        CiaynController c(fx.config(), &settings);
        QCOMPARE(c.selectedPreset(), QStringLiteral("demo"));
    }
};

QTEST_GUILESS_MAIN(ControllerTest)
#include "controller_test.moc"
