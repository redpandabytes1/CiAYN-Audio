// SPDX-License-Identifier: GPL-3.0-or-later
// PresetManager and the EngineControl preset hooks (Milestone 17), against
// the real ciayn-control-sim and temporary preset directories (never the
// user's): the listing with invalid / incompatible rows, name rules,
// startup replacements, the one-time migration of the M14-M16 preference,
// changes made by another process (the CLI) through the watcher, and a
// preset deleted while the GUI was disconnected: detach_preset is sent once
// the GUI reconnects. (The dialogs are covered by --self-test-presets; an
// uncertain load_config by engine_control_test's uncertainOutcome "e".)
//
// M18: the background jobs (export, import, backup, restore preview,
// restore, recovery): the GUI thread keeps ticking (max gap < 100 ms) while
// a 60 MB library is backed up, verified and restored with slowed fsyncs;
// progress, a single completion, busy state, cancellation, a library held by
// a writer, and recovery of an interrupted restore on reload.

#include "engine_control.h"
#include "preset_manager.h"
#include "runtime_client.h"

#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/backup.hpp>

#include <QDir>
#include <QElapsedTimer>
#include <QTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QUrl>

#include <functional>

#ifndef CIAYN_CONTROL_SIM
#define CIAYN_CONTROL_SIM ""
#endif

using namespace ciayn::gui;

namespace {

class Sim {
public:
    Sim(const QString& socket, QStringList extra = {}) : socket_(socket), extra_(std::move(extra)) {}
    ~Sim()
    {
        if (proc_.state() != QProcess::NotRunning) {
            proc_.terminate();
            if (!proc_.waitForFinished(5000))
                proc_.kill();
        }
    }
    bool start()
    {
        proc_.setProgram(QStringLiteral(CIAYN_CONTROL_SIM));
        proc_.setArguments(QStringList{QStringLiteral("--socket"), socket_} + extra_);
        proc_.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        proc_.start();
        return proc_.waitForStarted(5000)
               && QTest::qWaitFor([&] {
                      proc_.waitForReadyRead(50);
                      out_ += proc_.readAllStandardOutput();
                      return out_.contains("READY");
                  }, 5000);
    }

private:
    QString socket_;
    QStringList extra_;
    QProcess proc_;
    QByteArray out_;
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

QVariantMap row(const PresetManager& m, const QString& id)
{
    return m.preset(id);
}

QVariantMap neutralValues(EngineControl& e)
{
    QVariantMap v;
    for (const QString& id : e.parameterIds())
        v.insert(id, e.param(id).value(QStringLiteral("engineValue")));
    return v;
}

} // namespace

class PresetManagerTest : public QObject {
    Q_OBJECT

    QTemporaryDir tmp_;
    int n_{0};
    QString freshDir()
    {
        const QString base = tmp_.filePath(QStringLiteral("c%1").arg(++n_));
        QDir().mkpath(base);
        return base + QStringLiteral("/presets");
    }

private slots:
    // Runs `start` and measures the GUI thread's longest pause until the
    // job finishes. Returns the result map.
    QVariantMap runMeasured(PresetManager& m, const std::function<bool()>& start, qint64& maxGapMs,
                            int& progressSignals, bool& monotonic)
    {
        QSignalSpy finished(&m, &PresetManager::jobFinished);
        QTimer ticker;
        ticker.setInterval(10);
        QElapsedTimer clock;
        qint64 last = 0;
        maxGapMs = 0;
        progressSignals = 0;
        monotonic = true;
        double lastProgress = -1;
        QString lastStage;
        QObject::connect(&ticker, &QTimer::timeout, [&] {
            const qint64 now = clock.elapsed();
            maxGapMs = std::max(maxGapMs, now - last);
            last = now;
        });
        const auto conn = QObject::connect(&m, &PresetManager::jobChanged, [&] {
            if (!m.busy() || m.progress() < 0)
                return;
            ++progressSignals;
            const QString stage = m.progressText().section(QLatin1Char(' '), 0, 1);
            if (stage == lastStage && m.progress() < lastProgress)
                monotonic = false;
            lastStage = stage;
            lastProgress = m.progress();
        });
        clock.start();
        ticker.start();
        if (!start()) {
            QObject::disconnect(conn);
            return {};
        }
        [&] { QTRY_VERIFY_WITH_TIMEOUT(finished.count() >= 1, 120000); }();
        ticker.stop();
        QObject::disconnect(conn);
        QTest::qWait(50);
        [&] { QCOMPARE(finished.count(), 1); }();
        return finished.first().at(1).toMap();
    }

    void initTestCase()
    {
        QVERIFY(tmp_.isValid());
        QFile::setPermissions(tmp_.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        qunsetenv("CIAYN_PRESET_DIR");
        // Hermetic: the simulators started here must never see the user's
        // own preset library (~/.config/CiAYN/presets).
        const QString config = tmp_.filePath(QStringLiteral("xdg-config"));
        QVERIFY(QDir().mkpath(config));
        qputenv("XDG_CONFIG_HOME", config.toUtf8());
    }

    // An empty (absent) directory: factory rows only, startup neutral.
    void emptyDirectory()
    {
        PresetManager m(freshDir());
        QVERIFY(m.available());
        QCOMPARE(m.error(), QString());
        QCOMPARE(m.presets().size(), 2);
        QCOMPARE(m.startup(), QStringLiteral("neutral"));
        QCOMPARE(row(m, QStringLiteral("neutral")).value(QStringLiteral("startup")).toBool(), true);
        QCOMPARE(m.displayName(QStringLiteral("demo")), QStringLiteral("Demo"));
        QVERIFY(!QFileInfo::exists(m.directory()));   // listing creates nothing
    }

    void namesAndReplacements()
    {
        PresetManager m(freshDir());
        QVERIFY(!m.validateName(QString()).isEmpty());
        QVERIFY(!m.validateName(QStringLiteral("  ")).isEmpty());
        QVERIFY(!m.validateName(QString(65, QLatin1Char('x'))).isEmpty());
        QVERIFY(!m.validateName(QStringLiteral("neutral")).isEmpty());
        QVERIFY(!m.validateName(QStringLiteral("DEMO")).isEmpty());
        QVERIFY(!m.validateName(QStringLiteral("a\tb")).isEmpty());
        QVERIFY(m.validateName(QStringLiteral("Late night")).isEmpty());
        const QVariantMap made = m.duplicatePreset(QStringLiteral("demo"), QStringLiteral("Late night"));
        QVERIFY2(made.value(QStringLiteral("ok")).toBool(), qPrintable(made.value(QStringLiteral("message")).toString()));
        const QString id = made.value(QStringLiteral("id")).toString();
        QVERIFY(!m.validateName(QStringLiteral("LATE NIGHT")).isEmpty());          // case-insensitive
        QVERIFY(m.validateName(QStringLiteral("LATE NIGHT"), id).isEmpty());       // its own rename
        QCOMPARE(m.displayName(QStringLiteral("custom:") + id), QStringLiteral("Late night"));
        QStringList sel;
        for (const QVariant& r : m.startupReplacements(id))
            sel << r.toMap().value(QStringLiteral("selection")).toString();
        QCOMPARE(sel, (QStringList{QStringLiteral("neutral"), QStringLiteral("demo")}));
        const QVariantMap other = m.duplicatePreset(QStringLiteral("neutral"), QStringLiteral("Flat"));
        sel.clear();
        for (const QVariant& r : m.startupReplacements(id))
            sel << r.toMap().value(QStringLiteral("selection")).toString();
        QCOMPARE(sel.size(), 3);
        QVERIFY(sel.contains(QStringLiteral("custom:") + other.value(QStringLiteral("id")).toString()));
        // Factory presets are immutable.
        QCOMPARE(m.removePreset(QStringLiteral("neutral"), 0, {}).value(QStringLiteral("code")).toString(),
                 QStringLiteral("factory_immutable"));
    }

    // Corrupt and incompatible files are listed (not loadable), never dropped.
    void invalidRows()
    {
        const QString dir = freshDir();
        PresetManager m(dir);
        const QVariantMap good = m.duplicatePreset(QStringLiteral("neutral"), QStringLiteral("Good"));
        QVERIFY(good.value(QStringLiteral("ok")).toBool());
        QVariantMap content = m.read(good.value(QStringLiteral("id")).toString());
        QVERIFY(content.value(QStringLiteral("ok")).toBool());

        const QString badId = QStringLiteral("0123456789abcdef0123456789abcdef");
        QFile bad(dir + QLatin1Char('/') + badId + QStringLiteral(".json"));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("{ not json");
        bad.close();

        // A newer CiAYN's file: an unknown parameter makes it incompatible.
        QFile goodFile(dir + QLatin1Char('/') + good.value(QStringLiteral("id")).toString() + QStringLiteral(".json"));
        QVERIFY(goodFile.open(QIODevice::ReadOnly));
        QJsonObject doc = QJsonDocument::fromJson(goodFile.readAll()).object();
        goodFile.close();
        const QString newId = QStringLiteral("fedcba9876543210fedcba9876543210");
        doc.insert(QStringLiteral("id"), newId);
        doc.insert(QStringLiteral("name"), QStringLiteral("From the future"));
        QJsonObject params = doc.value(QStringLiteral("parameters")).toObject();
        params.insert(QStringLiteral("equalizer.foo"), 1);
        doc.insert(QStringLiteral("parameters"), params);
        QFile future(dir + QLatin1Char('/') + newId + QStringLiteral(".json"));
        QVERIFY(future.open(QIODevice::WriteOnly));
        future.write(QJsonDocument(doc).toJson());
        future.close();
        future.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        bad.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);

        m.reload();
        QCOMPARE(m.presets().size(), 5);
        const QVariantMap b = row(m, badId);
        QCOMPARE(b.value(QStringLiteral("status")).toString(), QStringLiteral("invalid"));
        QCOMPARE(b.value(QStringLiteral("loadable")).toBool(), false);
        QVERIFY(!b.value(QStringLiteral("error")).toString().isEmpty());
        const QVariantMap f = row(m, newId);
        QCOMPARE(f.value(QStringLiteral("status")).toString(), QStringLiteral("incompatible"));
        QVERIFY(f.value(QStringLiteral("error")).toString().contains(QStringLiteral("equalizer.foo")));
        QCOMPARE(f.value(QStringLiteral("loadable")).toBool(), false);
        QVERIFY(!m.read(newId).value(QStringLiteral("ok")).toBool());
        QVERIFY(m.parametersJson(badId).isEmpty());
        // Not usable as a startup replacement either; deleting it is allowed.
        for (const QVariant& r : m.startupReplacements(QString()))
            QVERIFY(!r.toMap().value(QStringLiteral("selection")).toString().contains(badId));
        QVERIFY(m.removePreset(badId, 0, {}).value(QStringLiteral("ok")).toBool());
        QVERIFY(!m.exists(badId));
    }

    // Another process (the CLI) changes the directory: the list follows.
    void watcherSeesOtherWriters()
    {
        const QString dir = freshDir();
        PresetManager gui(dir);
        PresetManager cli(dir);
        QVERIFY(cli.duplicatePreset(QStringLiteral("demo"), QStringLiteral("First")).value(QStringLiteral("ok")).toBool());
        // The directory did not exist when `gui` started watching.
        QTRY_VERIFY_WITH_TIMEOUT(gui.presets().size() == 3, 3000);
        const QString id = cli.presets().last().toMap().value(QStringLiteral("id")).toString();
        QVERIFY(cli.setStartup(QStringLiteral("custom:") + id).value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(gui.startup(), QStringLiteral("custom:") + id, 3000);
        QVERIFY(cli.renamePreset(id, 1, QStringLiteral("Renamed")).value(QStringLiteral("ok")).toBool());
        QTRY_COMPARE_WITH_TIMEOUT(gui.preset(id).value(QStringLiteral("name")).toString(), QStringLiteral("Renamed"), 3000);
        QVERIFY(cli.removePreset(id, 2, QStringLiteral("demo")).value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!gui.exists(id), 3000);
        QCOMPARE(gui.startup(), QStringLiteral("demo"));
    }

    void migration()
    {
        const QString dir = freshDir();
        {
            PresetManager m(dir);
            QVERIFY(m.migratePreferredPreset(QStringLiteral("demo")));
            QCOMPARE(m.startup(), QStringLiteral("demo"));
            // startup.json exists: never overwritten by the old preference.
            QVERIFY(!m.migratePreferredPreset(QStringLiteral("neutral")));
            QCOMPARE(m.startup(), QStringLiteral("demo"));
        }
        PresetManager m(freshDir());
        QVERIFY(!m.migratePreferredPreset(QStringLiteral("bogus")));
        QCOMPARE(m.startup(), QStringLiteral("neutral"));
    }

    // Deleted while the GUI was not connected (and the engine has no preset
    // directory, so no self-check): on reconnect the GUI detaches the engine.
    void detachAfterReconnect()
    {
        const QString sock = tmp_.filePath(QStringLiteral("e.sock"));
        Sim sim(sock);   // no --preset-dir
        QVERIFY(sim.start());
        PresetManager m(freshDir());
        EngineControl e(fast());
        e.setPresetManager(&m);
        e.setSocketPath(sock);
        QVERIFY(QTest::qWaitFor([&] { return e.connected() && e.sampleRate() > 0; }, 5000));
        QVERIFY(e.presetsSupported());

        QVariantMap v = neutralValues(e);
        v.insert(QStringLiteral("limiter.ceiling_db"), -5.0);
        const QVariantMap made = m.createPreset(QStringLiteral("Away"), {}, v);
        QVERIFY2(made.value(QStringLiteral("ok")).toBool(), qPrintable(made.value(QStringLiteral("message")).toString()));
        const QString id = made.value(QStringLiteral("id")).toString();
        QVERIFY(e.loadCustom(id).value(QStringLiteral("ok")).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(e.presetId() == id && e.settled(), 5000);
        QCOMPARE(e.presetSource(), QStringLiteral("custom"));
        QCOMPARE(e.preset(), QStringLiteral("Away"));
        QVERIFY(!e.presetModified());

        e.setSocketPath(tmp_.filePath(QStringLiteral("nowhere.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(!e.connected(), 3000);
        QVERIFY(m.removePreset(id, 1, {}).value(QStringLiteral("ok")).toBool());
        e.controlClient().clearSentLog();
        e.setSocketPath(sock);
        QTRY_VERIFY_WITH_TIMEOUT(e.presetSource() == QStringLiteral("unsaved"), 5000);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("detach_preset")), 1);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("set_parameters")), 0);
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("load_config")), 0);
        QCOMPARE(e.detachedFrom().value(QStringLiteral("id")).toString(), id);
        QCOMPARE(e.detachedFrom().value(QStringLiteral("reason")).toString(), QStringLiteral("deleted"));
        QVERIFY(e.presetModified());
        QCOMPARE(e.param(QStringLiteral("limiter.ceiling_db")).value(QStringLiteral("engineValue")).toDouble(), -5.0);
        QVERIFY(e.presetText().contains(QStringLiteral("Away")));
        QTest::qWait(500);   // not repeated
        QCOMPARE(countSent(e.controlClient(), QStringLiteral("detach_preset")), 1);
    }

    // ---------------------------------------------------------------- M18

    void jobsKeepTheGuiResponsive()
    {
        const QString dir = freshDir();
        QDir().mkpath(dir);
        QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        // 1000 x 60 KiB unreadable presets: a 60 MB library (backed up and
        // restored byte-exact, read-only).
        const QByteArray junk(60 * 1024, 'x');
        for (int i = 0; i < 1000; ++i) {
            QFile f(dir + QStringLiteral("/%1.json").arg(i, 32, 16, QLatin1Char('0')));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(junk);
            f.close();
            f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
        PresetManager m(dir);
        QCOMPARE(m.presets().size(), 1002);
        m.faults().fsync_delay_ms = 2;
        const QString backup = tmp_.filePath(QStringLiteral("big.ciayn-backup"));
        qint64 gap = 0;
        int signals_ = 0;
        bool mono = true;

        bool busyOk = false, exclusiveOk = false;
        QVariantMap r = runMeasured(m, [&]() -> bool {
            const bool ok = m.createBackup(backup, false);
            busyOk = m.busy();
            exclusiveOk = !m.createBackup(backup, true)   // one job at a time
                          && !m.exportPreset(QStringLiteral("demo"), backup + QStringLiteral(".x"), false);
            return ok;
        }, gap, signals_, mono);
        QVERIFY(busyOk);
        QVERIFY(exclusiveOk);
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(), qPrintable(r.value(QStringLiteral("message")).toString()));
        QCOMPARE(r.value(QStringLiteral("entries")).toInt(), 1000);
        QCOMPARE(r.value(QStringLiteral("unloadable")).toInt(), 1000);
        QVERIFY2(gap < 100, qPrintable(QStringLiteral("backup: GUI thread paused %1 ms").arg(gap)));
        QVERIFY2(signals_ >= 10 && mono, qPrintable(QStringLiteral("backup progress: %1 updates").arg(signals_)));
        QVERIFY(QFileInfo(backup).size() > 60 * 1024 * 1000);
        qInfo("backup of a 60 MB library: max GUI pause %lld ms, %d progress updates", gap, signals_);

        // Restore preview (reads, hashes and verifies 80 MB) into an empty library.
        PresetManager e(freshDir());
        e.faults().fsync_delay_ms = 2;
        r = runMeasured(e, [&] { return e.previewRestore(backup, QStringLiteral("replace"), {}, {}); }, gap, signals_, mono);
        QVERIFY(r.value(QStringLiteral("verified")).toBool());
        QCOMPARE(r.value(QStringLiteral("counts")).toMap().value(QStringLiteral("add_readonly")).toInt(), 1000);
        QVERIFY2(gap < 100, qPrintable(QStringLiteral("verify: GUI thread paused %1 ms").arg(gap)));
        qInfo("verification of an 80 MB backup: max GUI pause %lld ms", gap);
        const QString fp = r.value(QStringLiteral("fingerprint")).toString();

        // Restore: 1000 files staged with slowed fsyncs.
        r = runMeasured(e, [&] {
            return e.restoreBackup(backup, QStringLiteral("replace"), {}, {}, fp);
        }, gap, signals_, mono);
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(), qPrintable(r.value(QStringLiteral("message")).toString()));
        QVERIFY(r.value(QStringLiteral("exact")).toBool());
        QVERIFY(r.value(QStringLiteral("message")).toString().contains(QStringLiteral("exactly")));
        QVERIFY2(gap < 100, qPrintable(QStringLiteral("restore: GUI thread paused %1 ms").arg(gap)));
        QVERIFY2(signals_ >= 10 && mono, qPrintable(QStringLiteral("restore progress: %1 updates").arg(signals_)));
        qInfo("restore of 1000 files: max GUI pause %lld ms, %d progress updates", gap, signals_);
        QCOMPARE(e.presets().size(), 1002);
        QVERIFY(!e.busy());
    }

    void cancelAndErrors()
    {
        // A backup to restore: three presets.
        PresetManager src(freshDir());
        for (const char* n : {"One", "Two", "Three"})
            QVERIFY(src.duplicatePreset(QStringLiteral("demo"), QString::fromLatin1(n)).value(QStringLiteral("ok")).toBool());
        const QString backup = tmp_.filePath(QStringLiteral("three.ciayn-backup"));
        QSignalSpy done(&src, &PresetManager::jobFinished);
        QVERIFY(src.createBackup(backup, true));
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, 10000);

        // Cancel during staging: nothing changes.
        const QString dir = freshDir();
        PresetManager m(dir);
        m.faults().fsync_delay_ms = 400;
        QSignalSpy fin(&m, &PresetManager::jobFinished);
        QVERIFY(m.restoreBackup(backup, QStringLiteral("merge"), {}, {}, {}));
        QTRY_VERIFY_WITH_TIMEOUT(m.progressText().contains(QStringLiteral("Preparing")), 10000);
        QVERIFY(m.canCancel());
        m.cancelJob();
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 10000);
        const QVariantMap r = fin.first().at(1).toMap();
        QVERIFY(!r.value(QStringLiteral("ok")).toBool());
        QVERIFY(r.value(QStringLiteral("cancelled")).toBool());
        QCOMPARE(m.presets().size(), 2);
        QCOMPARE(QDir(dir).entryList({QStringLiteral(".restore-*")}, QDir::Files | QDir::Hidden).size(), 0);

        // A corrupted backup: verification fails, reported verbatim.
        QFile f(backup);
        QVERIFY(f.open(QIODevice::ReadWrite));
        f.seek(f.size() / 2);
        f.write("#");
        f.close();
        fin.clear();
        QVERIFY(m.previewRestore(backup, QStringLiteral("merge"), {}, {}));
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 10000);
        const QVariantMap bad = fin.first().at(1).toMap();
        QVERIFY(!bad.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bad.value(QStringLiteral("code")).toString(), QStringLiteral("integrity"));
        QVERIFY(bad.value(QStringLiteral("message")).toString().contains(QStringLiteral("cannot be used")));

        // Export / import result maps.
        fin.clear();
        const QString exp = tmp_.filePath(QStringLiteral("demo.ciayn-preset.json"));
        QVERIFY(m.exportPreset(QStringLiteral("demo"), QUrl::fromLocalFile(exp).toString(), false));
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 10000);
        QVERIFY(fin.first().at(1).toMap().value(QStringLiteral("ok")).toBool());
        QVERIFY(QFileInfo::exists(exp));
        fin.clear();
        QVERIFY(m.previewImport(exp, {}, QStringLiteral("rename")));
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 10000);
        const QVariantMap plan = fin.first().at(1).toMap();
        QCOMPARE(plan.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
        QCOMPARE(plan.value(QStringLiteral("origin")).toString(), QStringLiteral("factory"));
        fin.clear();
        QVERIFY(m.importPreset(exp, {}, QStringLiteral("rename"), plan.value(QStringLiteral("fingerprint")).toString()));
        QTRY_COMPARE_WITH_TIMEOUT(fin.count(), 1, 10000);
        QVERIFY(fin.first().at(1).toMap().value(QStringLiteral("imported")).toBool());
        QCOMPARE(m.presets().size(), 3);
    }

    void busyLibraryAndRecovery()
    {
        const QString dir = freshDir();
        PresetManager m(dir);
        QVERIFY(m.duplicatePreset(QStringLiteral("demo"), QStringLiteral("Kept")).value(QStringLiteral("ok")).toBool());
        QCOMPARE(m.presets().size(), 3);
        {
            // A writer holds the library: the list is kept, the error says busy.
            ciayn::presets::PresetStore st;
            QVERIFY(st.open(dir.toStdString(), false).ok);
            ciayn::control::DirLock held;
            std::string error;
            QVERIFY(held.lock(st.dir_fd(), ".lock", ciayn::control::DirLock::Kind::exclusive,
                              std::chrono::milliseconds(1000), error));
            QElapsedTimer t;
            t.start();
            m.reload();
            QVERIFY(t.elapsed() < 1000);
            QCOMPARE(m.presets().size(), 3);
            QVERIFY2(m.error().contains(QStringLiteral("being changed")), qPrintable(m.error()));
        }
        QTRY_VERIFY_WITH_TIMEOUT(m.error().isEmpty(), 3000);   // retried by itself
        QCOMPARE(m.presets().size(), 3);

        // An interrupted restore (a crash mid-apply) is rolled back on reload.
        const QString other = freshDir();
        {
            ciayn::presets::PresetStore st;
            QVERIFY(st.open(other.toStdString(), true).ok);
            ciayn::presets::Preset p;
            QVERIFY(st.create("Other", "", *ciayn::presets::factory_config("neutral"), {}, 0, p).ok);
            std::string text;
            QVERIFY(ciayn::presets::make_backup(st, text).ok);
            const ciayn::presets::VerifyResult v = ciayn::presets::verify_backup(text);
            ciayn::presets::PresetStore target;
            QVERIFY(target.open(dir.toStdString(), false).ok);
            target.faults.restore_at = {'G', 0, true};
            ciayn::presets::RestoreOptions o;
            o.mode = ciayn::presets::RestoreMode::replace;
            QVERIFY(!target.restore(v.backup, o, {}, {}).ok);
            QVERIFY(target.restore_pending());
        }
        m.reload();
        QCOMPARE(m.presets().size(), 3);
        QCOMPARE(m.preset(m.presets().at(2).toMap().value(QStringLiteral("id")).toString()).value(QStringLiteral("name")).toString(),
                 QStringLiteral("Kept"));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral("/.restore-journal")));
    }
};

QTEST_GUILESS_MAIN(PresetManagerTest)
#include "preset_manager_test.moc"
