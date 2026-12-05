// PresetManager and the EngineControl preset hooks (Milestone 17), against
// the real ciayn-control-sim and temporary preset directories (never the
// user's): the listing with invalid / incompatible rows, name rules,
// startup replacements, the one-time migration of the M14-M16 preference,
// changes made by another process (the CLI) through the watcher, and a
// preset deleted while the GUI was disconnected: detach_preset is sent once
// the GUI reconnects. (The dialogs are covered by --self-test-presets; an
// uncertain load_config by engine_control_test's uncertainOutcome "e".)

#include "engine_control.h"
#include "preset_manager.h"
#include "runtime_client.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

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
    void initTestCase()
    {
        QVERIFY(tmp_.isValid());
        QFile::setPermissions(tmp_.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        qunsetenv("CIAYN_PRESET_DIR");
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
};

QTEST_GUILESS_MAIN(PresetManagerTest)
#include "preset_manager_test.moc"
