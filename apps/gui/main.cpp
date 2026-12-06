// ciayn-audio-gui - CiAYN Audio desktop GUI (Milestone 14; live controls
// since Milestone 16).
//
// Qt6/QML front end. Routing goes through tools/ciayn-routing via
// CiaynController; DSP parameters and presets of the running engine go
// through its runtime control socket via EngineControl. The GUI never
// touches DSP objects or the audio callback.
//
// Options:
//   --helper PATH     ciayn-routing to use ($CIAYN_ROUTING_HELPER; default:
//                     next to this binary, else the source tree's tools/)
//   --binary PATH     ciayn-audio passed to the helper ($CIAYN_AUDIO_BINARY;
//                     default: next to this binary)
//   --settings FILE   use an INI file for GUI preferences (tests)
//   --self-test       load the UI, visit every page, wait for one status
//                     update (or check the missing-helper notice), report
//                     QML warnings, close the window and exit (0 = success)
//   --screenshots DIR with --self-test: save a PNG of every page
//   --control-socket PATH
//                     the engine's runtime control socket ($CIAYN_CONTROL_SOCKET;
//                     default: the one `ciayn-routing status` reports) (M16)
//   --self-test-controls, --self-test-live-controls
//                     live-control self-tests (see controls_self_test.h)
//   --preset-dir DIR  user preset directory ($CIAYN_PRESET_DIR; default:
//                     $XDG_CONFIG_HOME/CiAYN/presets). Self-tests use a
//                     temporary directory unless one is given. (M17)
//   --self-test-presets
//                     the preset workflow through the real UI against
//                     ciayn-control-sim (see controls_self_test.h)
//   --self-test-live-transfer
//                     M18 export / import / backup / restore through the real
//                     UI on the real engine (needs CIAYN_GUI_TEST_UNITS=
//                     ciayn-test-* and --preset-dir; see controls_self_test.h)
//   --self-test-routing
//                     live test: press Enable (confirming the first-start
//                     dialog), Bypass, Resume and Stop in the real UI, waiting
//                     for each state. Refuses to run unless
//                     CIAYN_GUI_TEST_UNITS names ciayn-test-* units and
//                     CIAYN_GUI_TEST_RUNTIME a private PipeWire runtime dir
//                     (M19: every helper call then drives only the private
//                     test stack, never the real session).
//
// Test environment (M19), passed to every ciayn-routing call:
//   CIAYN_GUI_TEST_UNITS=ciayn-test-…   --test-units
//   CIAYN_GUI_TEST_RUNTIME=DIR          --test-runtime
//   CIAYN_GUI_TEST_ENV=K=V[;K=V…]       --test-env (each)

#include "src/app_settings.h"
#include "src/ciayn_controller.h"
#include "src/engine_control.h"
#include "src/preset_manager.h"
#include "controls_self_test.h"

#include <QCommandLineParser>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QQmlApplicationEngine>
#include <QQmlEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QTimer>
#include <QtQml/QQmlExtensionPlugin>

#include <cmath>
#include <cstdio>
#include <memory>

Q_IMPORT_QML_PLUGIN(CiAYN_GuiPlugin)

#ifndef CIAYN_SOURCE_DIR
#define CIAYN_SOURCE_DIR ""
#endif
#ifndef CIAYN_VERSION
#define CIAYN_VERSION "0.0.0"
#endif

namespace {

using ciayn::gui::AppSettings;
using ciayn::gui::CiaynController;
using ciayn::gui::EngineControl;
using ciayn::gui::PresetManager;

QString firstExecutable(const QStringList& candidates)
{
    for (const QString& c : candidates) {
        const QFileInfo fi(c);
        if (!c.isEmpty() && fi.isFile() && fi.isExecutable())
            return fi.absoluteFilePath();
    }
    return candidates.isEmpty() ? QString() : candidates.first();
}

// The window icon, drawn here (no image assets or SVG module needed):
// a rounded dark tile with a teal waveform passing through a limiter line.
QIcon makeIcon()
{
    QIcon icon;
    for (int size : {16, 32, 48, 64, 128, 256}) {
        QImage img(size, size, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.setRenderHint(QPainter::Antialiasing);
        const double s = size;
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x16, 0x1b, 0x22));
        p.drawRoundedRect(QRectF(0, 0, s, s), s * 0.22, s * 0.22);
        QPainterPath wave;
        for (int i = 0; i <= 64; ++i) {
            const double x = s * (0.14 + 0.72 * i / 64.0);
            const double env = std::sin(M_PI * i / 64.0);
            const double y = s * 0.5 - s * 0.26 * env * std::sin(i * 0.55);
            if (i == 0)
                wave.moveTo(x, y);
            else
                wave.lineTo(x, y);
        }
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(0x2d, 0xd4, 0xbf), std::max(1.5, s * 0.06), Qt::SolidLine,
                      Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(wave);
        p.setPen(QPen(QColor(0xf5, 0x9e, 0x0b, 200), std::max(1.0, s * 0.025)));
        p.drawLine(QPointF(s * 0.14, s * 0.27), QPointF(s * 0.86, s * 0.27));
        p.end();
        icon.addPixmap(QPixmap::fromImage(img));
    }
    return icon;
}

// Runs the event loop for `ms` milliseconds.
void pump(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

// Runs the event loop until pred() holds or timeoutMs elapses.
template <typename Pred>
bool waitUntil(Pred pred, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!pred()) {
        if (t.elapsed() > timeoutMs)
            return false;
        pump(100);
    }
    return true;
}

int runSelfTest(QGuiApplication& app, QObject* root, CiaynController& controller,
                AppSettings* settings, const QStringList& warnings, const QString& screenshotDir)
{
    auto* window = qobject_cast<QQuickWindow*>(root);
    QStringList failures;
    {
        // QML must use main()'s instances, not singletons of its own.
        QQmlEngine* engine = qmlEngine(root);
        auto* qmlSettings = engine != nullptr ? engine->singletonInstance<AppSettings*>(
                                QStringLiteral("CiAYN.Gui"), QStringLiteral("AppSettings")) : nullptr;
        auto* qmlController = engine != nullptr ? engine->singletonInstance<CiaynController*>(
                                  QStringLiteral("CiAYN.Gui"), QStringLiteral("CiaynController")) : nullptr;
        auto* qmlEngineControl = engine != nullptr ? engine->singletonInstance<EngineControl*>(
                                     QStringLiteral("CiAYN.Gui"), QStringLiteral("EngineControl")) : nullptr;
        const bool same = qmlSettings == settings && qmlController == &controller
                          && qmlEngineControl == EngineControl::instance();
        std::printf("[self-test] QML singletons are the application's instances: %s\n", same ? "yes" : "NO");
        if (!same)
            failures << QStringLiteral("QML singleton instances differ from main()'s");
    }
    if (!screenshotDir.isEmpty() && !QDir().mkpath(screenshotDir))
        failures << QStringLiteral("cannot create %1").arg(screenshotDir);
    const int pages = root->property("pageCount").toInt();
    if (pages != 6)
        failures << QStringLiteral("expected 6 pages, found %1").arg(pages);
    for (int i = 0; i < pages; ++i) {
        root->setProperty("currentPage", i);
        QCoreApplication::processEvents();
        QObject* page = root->findChild<QObject*>(QStringLiteral("page%1").arg(i));
        const bool visible = page != nullptr && page->property("visible").toBool();
        std::printf("[self-test] page %d %-28s %s\n", i,
                    page != nullptr ? qPrintable(page->property("title").toString()) : "(missing)",
                    visible ? "loaded and visible" : "NOT VISIBLE");
        if (!visible)
            failures << QStringLiteral("page %1 not shown").arg(i);
        if (!screenshotDir.isEmpty() && window != nullptr) {
            pump(700);   // let the page, its canvases and preset data render
            const QString file = QDir(screenshotDir).filePath(QStringLiteral("page%1.png").arg(i));
            if (!window->grabWindow().save(file))
                failures << QStringLiteral("cannot save %1").arg(file);
        }
    }
    root->setProperty("currentPage", 0);

    if (!controller.helperAvailable()) {
        // Missing helper: the notice must be shown and nothing may be run.
        pump(500);
        const bool noticed = controller.lastError().contains(QStringLiteral("not found"));
        const bool idle = controller.statusProcess().startCount() == 0
                          && controller.commandProcess().startCount() == 0;
        std::printf("[self-test] helper missing: notice %s; processes started: %d\n",
                    noticed ? "shown" : "NOT shown",
                    controller.statusProcess().startCount() + controller.commandProcess().startCount());
        std::printf("[self-test] last error shown: %s\n", qPrintable(controller.lastError()));
        QStringList missing;
        if (!noticed)
            missing << QStringLiteral("missing-helper notice not shown");
        if (!idle)
            missing << QStringLiteral("a process was started without a helper");
        for (const QString& w : warnings)
            missing << QStringLiteral("QML warning: ") + w;
        for (const QString& f : missing)
            std::printf("[self-test] FAIL: %s\n", qPrintable(f));
        std::printf("[self-test] %s\n", missing.isEmpty() && failures.isEmpty() ? "PASS" : "FAILED");
        std::fflush(stdout);
        if (window != nullptr)
            window->close();
        return missing.isEmpty() && failures.isEmpty() ? 0 : 1;
    }

    // Wait (without blocking the event loop) for one status update.
    bool got = controller.hasStatus();
    if (!got) {
        QEventLoop loop;
        QObject::connect(&controller, &CiaynController::statusReceived, &loop, &QEventLoop::quit);
        QTimer::singleShot(10000, &loop, &QEventLoop::quit);
        loop.exec();
        got = controller.hasStatus();
    }
    // Let bindings settle, including the preset-info request.
    QEventLoop settle;
    QTimer::singleShot(1500, &settle, &QEventLoop::quit);
    settle.exec();

    std::printf("[self-test] status received: %s; PipeWire: %s; routing: %s; preset shown: %s; "
                "output: %s\n",
                got ? "yes" : "no",
                controller.pipewireState() == CiaynController::PipeWireConnected ? "connected"
                : controller.pipewireState() == CiaynController::PipeWireUnavailable ? "unavailable"
                                                                                     : "unknown",
                qPrintable(controller.routingStateText()),
                qPrintable(controller.displayedPreset()),
                qPrintable(controller.currentOutput().value(QStringLiteral("description")).toString()));
    if (!controller.lastError().isEmpty())
        std::printf("[self-test] last error shown: %s\n", qPrintable(controller.lastError()));
    if (!got)
        failures << QStringLiteral("no status update within 10 s");
    for (const QString& w : warnings)
        failures << QStringLiteral("QML warning: ") + w;
    for (const QString& f : failures)
        std::printf("[self-test] FAIL: %s\n", qPrintable(f));
    std::printf("[self-test] %s\n", failures.isEmpty() ? "PASS" : "FAILED");
    std::fflush(stdout);
    Q_UNUSED(app);
    // Close like a user would: Main.qml's onClosing saves the window state
    // and leaves routing alone.
    if (window != nullptr)
        window->close();
    return failures.isEmpty() ? 0 : 1;
}

// Live routing test through the real UI buttons (see the header comment).
int runRoutingSelfTest(QObject* root, CiaynController& controller, const QStringList& warnings)
{
    QStringList failures;
    QObject::connect(&controller, &CiaynController::commandFinished, &controller,
                     [&failures, &controller](const QString& command, bool ok) {
                         std::printf("[live] command %s finished: %s\n", qPrintable(command),
                                     ok ? "ok" : "FAILED");
                         std::fflush(stdout);
                         if (!ok)
                             failures << QStringLiteral("%1 failed: %2").arg(command, controller.lastError());
                     });
    const auto press = [&](const char* name) {
        QObject* button = root->findChild<QObject*>(QString::fromLatin1(name));
        if (button == nullptr) {
            failures << QStringLiteral("button %1 not found").arg(QString::fromLatin1(name));
            return false;
        }
        if (!button->property("enabled").toBool()) {
            failures << QStringLiteral("button %1 is disabled").arg(QString::fromLatin1(name));
            return false;
        }
        std::printf("[live] press %s (\"%s\")\n", name, qPrintable(button->property("text").toString()));
        std::fflush(stdout);
        QMetaObject::invokeMethod(button, "clicked");
        return true;
    };
    const auto step = [&](const char* label, auto pred, int timeoutMs = 15000) {
        const bool ok = waitUntil([&] { return !controller.busy() && pred(); }, timeoutMs);
        std::printf("[live] state %s: %s (routing: %s)\n", label, ok ? "reached" : "TIMEOUT",
                    qPrintable(controller.routingStateText()));
        std::fflush(stdout);
        if (!ok)
            failures << QStringLiteral("state %1 not reached").arg(QString::fromLatin1(label));
        pump(2000);   // hold, so an external checker can inspect the graph
        return ok;
    };

    // A dialog's accept button, once it is shown (M19: guard install and
    // the first-start confirmation are explicit, in the real UI).
    const auto accept = [&](const char* dialog, const char* button) {
        const bool shown = waitUntil([&] {
            QObject* d = root->findChild<QObject*>(QString::fromLatin1(dialog));
            return d != nullptr && d->property("opened").toBool();
        }, 5000);
        if (!shown) {
            failures << QStringLiteral("dialog %1 not shown").arg(QString::fromLatin1(dialog));
            return false;
        }
        return press(button);
    };

    root->setProperty("currentPage", 0);
    bool ok = step("initial-off", [&] {
        const auto s = controller.routingState();
        return controller.hasStatus()
               && (s == CiaynController::RoutingOff || s == CiaynController::RoutingGuardMissing);
    });
    if (ok && controller.routingState() == CiaynController::RoutingGuardMissing)
        ok = press("enableButton") && accept("guardDialog", "guardDialogAccept")
             && waitUntil([&] { return !controller.busy() && controller.guardInstalled(); }, 15000);
    else
        ok = ok && press("enableButton");
    // First start: the confirmation (temporary settings: never accepted).
    ok = ok && accept("startDialog", "startDialogAccept")
         && step("active", [&] { return controller.routingState() == CiaynController::RoutingActive; }, 90000);
    ok = ok && press("bypassButton")
         && step("bypassed", [&] { return controller.routingState() == CiaynController::RoutingBypassed; });
    ok = ok && press("bypassButton")
         && step("resumed", [&] { return controller.routingState() == CiaynController::RoutingActive; });
    ok = ok && press("stopButton")
         && step("off", [&] { return controller.routingState() == CiaynController::RoutingOff; });
    Q_UNUSED(ok);

    for (const QString& w : warnings)
        failures << QStringLiteral("QML warning: ") + w;
    for (const QString& f : failures)
        std::printf("[live] FAIL: %s\n", qPrintable(f));
    std::printf("[live] %s\n", failures.isEmpty() ? "PASS" : "FAILED");
    std::fflush(stdout);
    return failures.isEmpty() ? 0 : 1;
}

// M19 states through the real UI against tests/gui/fake-ciayn-routing-m19
// (state files in $CIAYN_FAKE_STATE; nothing real is touched): guard
// install and first-start dialogs, Processing, Failed with Retry and Stop,
// held streams, guard lost, and a second start without the confirmation.
int runStatesSelfTest(QObject* root, CiaynController& controller, const QStringList& warnings)
{
    QStringList failures;
    const QString dir = qEnvironmentVariable("CIAYN_FAKE_STATE");
    const auto setFile = [&](const char* name, const QByteArray& content) {
        QFile f(dir + QLatin1Char('/') + QString::fromLatin1(name));
        if (f.open(QIODevice::WriteOnly)) {
            f.write(content);
            f.close();
        }
    };
    const auto removeFile = [&](const char* name) { QFile::remove(dir + QLatin1Char('/') + QString::fromLatin1(name)); };
    const auto obj = [&](const char* name) { return root->findChild<QObject*>(QString::fromLatin1(name)); };
    const auto expect = [&](bool ok, const QString& what) {
        std::printf("[states] %s: %s\n", ok ? "ok  " : "FAIL", qPrintable(what));
        std::fflush(stdout);
        if (!ok)
            failures << what;
        return ok;
    };
    const auto button = [&](const char* name, bool visible, bool enabled) {
        QObject* b = obj(name);
        return b != nullptr && b->property("visible").toBool() == visible
               && (!visible || b->property("enabled").toBool() == enabled);
    };
    const auto press = [&](const char* name) {
        QObject* b = obj(name);
        if (b == nullptr || !b->property("enabled").toBool() || !b->property("visible").toBool())
            return expect(false, QStringLiteral("press %1").arg(QString::fromLatin1(name)));
        QMetaObject::invokeMethod(b, "clicked");
        return true;
    };
    const auto opened = [&](const char* dialog) {
        return waitUntil([&] { QObject* d = obj(dialog); return d && d->property("opened").toBool(); }, 3000);
    };
    const auto state = [&](CiaynController::RoutingState s) {
        controller.refresh();
        return waitUntil([&] { return !controller.busy() && controller.routingState() == s; }, 5000);
    };

    root->setProperty("currentPage", 0);
    expect(state(CiaynController::RoutingGuardMissing), QStringLiteral("initial: off, guard not installed"));
    expect(button("enableButton", true, true) && button("stopButton", true, false) && button("retryButton", false, false),
           QStringLiteral("off: Enable enabled, Stop disabled, no Retry"));
    press("enableButton");
    expect(opened("guardDialog"), QStringLiteral("Enable without the guard opens the guard dialog"));
    expect(!QFile::exists(dir + QStringLiteral("/guard")), QStringLiteral("the guard is not installed before the user accepts"));
    press("guardDialogAccept");
    expect(opened("startDialog"), QStringLiteral("after installing the guard: the first-start confirmation"));
    expect(QFile::exists(dir + QStringLiteral("/guard")), QStringLiteral("guard installed on request"));
    press("startDialogAccept");
    expect(state(CiaynController::RoutingActive) && controller.routingStateText() == QStringLiteral("Processing"),
           QStringLiteral("confirmed: Processing"));
    expect(button("enableButton", true, false) && button("stopButton", true, true) && button("bypassButton", true, true),
           QStringLiteral("processing: Stop and Bypass enabled, Enable disabled"));

    setFile("held", "1");
    expect(state(CiaynController::RoutingActive)
               && waitUntil([&] { QObject* n = obj("heldStreamsNotice"); return n && n->property("visible").toBool(); }, 3000),
           QStringLiteral("held streams: notice shown, still Processing"));

    setFile("safety", "failed");
    setFile("failure", "E4");
    expect(state(CiaynController::RoutingFailed) && controller.routingStateText().contains(QStringLiteral("muted")),
           QStringLiteral("failed: state Failed — muted"));
    expect(button("retryButton", true, true) && button("stopButton", true, true) && button("enableButton", true, false),
           QStringLiteral("failed: Retry and Stop available, Enable not"));
    expect(controller.failureText().startsWith(QStringLiteral("E4")), QStringLiteral("failed: reason shown"));
    press("retryButton");
    expect(state(CiaynController::RoutingActive), QStringLiteral("Retry: Processing again"));

    setFile("safety", "guard-lost");
    expect(state(CiaynController::RoutingGuardLost) && button("retryButton", true, true),
           QStringLiteral("guard lost: Retry offered"));
    setFile("safety", "ready-idle");
    expect(state(CiaynController::RoutingReadyIdle) && controller.routingStateText() != QStringLiteral("Processing"),
           QStringLiteral("ready-idle: not shown as Processing"));
    setFile("safety", "arming");
    expect(state(CiaynController::RoutingSecuring) && controller.muted(), QStringLiteral("arming: Securing, muted"));
    setFile("safety", "processing");
    expect(state(CiaynController::RoutingActive), QStringLiteral("processing again"));

    press("stopButton");
    expect(state(CiaynController::RoutingOff), QStringLiteral("Stop: off"));
    press("enableButton");
    pump(500);
    QObject* sd = obj("startDialog");
    expect(sd && !sd->property("opened").toBool(), QStringLiteral("second start: no confirmation again"));
    expect(state(CiaynController::RoutingActive), QStringLiteral("second start: Processing"));
    press("stopButton");
    state(CiaynController::RoutingOff);
    removeFile("held");

    for (const QString& w : warnings)
        failures << QStringLiteral("QML warning: ") + w;
    for (const QString& f : failures)
        std::printf("[states] FAIL: %s\n", qPrintable(f));
    std::printf("[states] %s\n", failures.isEmpty() ? "PASS" : "FAILED");
    std::fflush(stdout);
    return failures.isEmpty() ? 0 : 1;
}

} // namespace

int main(int argc, char* argv[])
{
    QGuiApplication app(argc, argv);
    QGuiApplication::setOrganizationName(QStringLiteral("CiAYN"));
    QGuiApplication::setApplicationName(QStringLiteral("CiAYN Audio"));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("CiAYN Audio"));
    QGuiApplication::setApplicationVersion(QStringLiteral(CIAYN_VERSION));
    QGuiApplication::setDesktopFileName(QStringLiteral("ciayn-audio-gui"));
    QGuiApplication::setWindowIcon(makeIcon());
    // Our own controls are styled in QML; the Basic style is fully customisable.
    QQuickStyle::setStyle(QStringLiteral("Basic"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("CiAYN Audio desktop GUI"));
    parser.addHelpOption();
    parser.addVersionOption();
    const QCommandLineOption helperOpt(QStringLiteral("helper"),
                                       QStringLiteral("ciayn-routing helper to use."),
                                       QStringLiteral("path"));
    const QCommandLineOption binaryOpt(QStringLiteral("binary"),
                                       QStringLiteral("ciayn-audio binary for the helper."),
                                       QStringLiteral("path"));
    const QCommandLineOption settingsOpt(QStringLiteral("settings"),
                                         QStringLiteral("INI file for GUI preferences."),
                                         QStringLiteral("file"));
    const QCommandLineOption selfTestOpt(QStringLiteral("self-test"),
                                         QStringLiteral("Load every page, report and exit."));
    const QCommandLineOption screenshotsOpt(QStringLiteral("screenshots"),
                                            QStringLiteral("With --self-test: save page PNGs here."),
                                            QStringLiteral("dir"));
    const QCommandLineOption controlSocketOpt(
        QStringLiteral("control-socket"),
        QStringLiteral("Runtime control socket of the engine (default: the one ciayn-routing reports)."),
        QStringLiteral("path"));
    const QCommandLineOption controlsTestOpt(
        QStringLiteral("self-test-controls"),
        QStringLiteral("Drive every live control against ciayn-control-sim (needs --control-socket or a helper reporting one)."));
    const QCommandLineOption liveControlsTestOpt(
        QStringLiteral("self-test-live-controls"),
        QStringLiteral("Scripted live-control sequence on the real engine (needs CIAYN_GUI_TEST_UNITS=ciayn-test-*)."));
    const QCommandLineOption routingTestOpt(
        QStringLiteral("self-test-routing"),
        QStringLiteral("Live Enable/Bypass/Stop test on a private test stack (needs CIAYN_GUI_TEST_UNITS=ciayn-test-*)."));
    const QCommandLineOption presetDirOpt(QStringLiteral("preset-dir"),
                                          QStringLiteral("User preset directory (default: $XDG_CONFIG_HOME/CiAYN/presets)."),
                                          QStringLiteral("dir"));
    const QCommandLineOption presetsTestOpt(
        QStringLiteral("self-test-presets"),
        QStringLiteral("Drive the preset workflow against ciayn-control-sim (pass the simulator's --preset-dir)."));
    const QCommandLineOption statesTestOpt(
        QStringLiteral("self-test-states"),
        QStringLiteral("M19 routing states and dialogs through the real UI (use with "
                       "--helper tests/gui/fake-ciayn-routing-m19; state in a temporary directory)."));
    const QCommandLineOption liveTransferTestOpt(
        QStringLiteral("self-test-live-transfer"),
        QStringLiteral("Live export/import/backup/restore on the real engine (needs CIAYN_GUI_TEST_UNITS=ciayn-test-* "
                       "and --preset-dir)."));
    parser.addOptions({helperOpt, binaryOpt, settingsOpt, selfTestOpt, screenshotsOpt, controlSocketOpt,
                       controlsTestOpt, liveControlsTestOpt, routingTestOpt, presetDirOpt, presetsTestOpt,
                       liveTransferTestOpt, statesTestOpt});
    parser.process(app);

    const QString appDir = QCoreApplication::applicationDirPath();
    const QString helper = parser.isSet(helperOpt) ? parser.value(helperOpt)
                           : !qEnvironmentVariableIsEmpty("CIAYN_ROUTING_HELPER")
                               ? qEnvironmentVariable("CIAYN_ROUTING_HELPER")
                               : firstExecutable({appDir + QStringLiteral("/ciayn-routing"),
                                                  QStringLiteral(CIAYN_SOURCE_DIR)
                                                      + QStringLiteral("/tools/ciayn-routing")});
    const QString binary = parser.isSet(binaryOpt) ? parser.value(binaryOpt)
                           : !qEnvironmentVariableIsEmpty("CIAYN_AUDIO_BINARY")
                               ? qEnvironmentVariable("CIAYN_AUDIO_BINARY")
                               : appDir + QStringLiteral("/ciayn-audio");

    // Self-test never writes the user's preferences.
    QTemporaryDir tempSettings;
    const bool routingTest = parser.isSet(routingTestOpt);
    const bool controlsTest = parser.isSet(controlsTestOpt);
    const bool liveControlsTest = parser.isSet(liveControlsTestOpt);
    const bool presetsTest = parser.isSet(presetsTestOpt);
    const bool liveTransferTest = parser.isSet(liveTransferTestOpt);
    const bool statesTest = parser.isSet(statesTestOpt);
    QTemporaryDir fakeState;
    if (statesTest)
        qputenv("CIAYN_FAKE_STATE", fakeState.path().toUtf8());   // before any helper call
    const bool selfTest = parser.isSet(selfTestOpt) || routingTest || controlsTest || liveControlsTest || presetsTest
                          || liveTransferTest || statesTest;
    if (liveTransferTest && !parser.isSet(presetDirOpt)) {
        std::fprintf(stderr, "--self-test-live-transfer needs --preset-dir (the engine's temporary preset directory).\n");
        return 2;
    }
    const QString testUnits = qEnvironmentVariable("CIAYN_GUI_TEST_UNITS");
    const QString testRuntime = qEnvironmentVariable("CIAYN_GUI_TEST_RUNTIME");
    if (!testUnits.isEmpty() && (!testUnits.startsWith(QStringLiteral("ciayn-test-")) || testRuntime.isEmpty())) {
        std::fprintf(stderr, "CIAYN_GUI_TEST_UNITS must start with ciayn-test- and needs CIAYN_GUI_TEST_RUNTIME.\n");
        return 2;
    }
    if ((routingTest || liveControlsTest || liveTransferTest) && testUnits.isEmpty()) {
        std::fprintf(stderr, "--self-test-routing / --self-test-live-controls / --self-test-live-transfer need "
                             "CIAYN_GUI_TEST_UNITS=ciayn-test-<prefix> and CIAYN_GUI_TEST_RUNTIME=<private "
                             "PipeWire runtime dir>; refusing to touch real routing.\n");
        return 2;
    }
    const QString settingsFile = parser.isSet(settingsOpt) ? parser.value(settingsOpt)
                                 : selfTest ? tempSettings.filePath(QStringLiteral("gui.ini"))
                                            : QString();
    const auto settingsOwner = settingsFile.isEmpty() ? std::make_unique<AppSettings>(nullptr)
                                                      : std::make_unique<AppSettings>(settingsFile);
    AppSettings& settings = *settingsOwner;
    AppSettings::setInstance(&settings);

    // User presets (M17). Self-tests never touch the user's presets.
    QTemporaryDir tempPresets;
    const QString presetDir = parser.isSet(presetDirOpt)                ? parser.value(presetDirOpt)
                              : !qEnvironmentVariableIsEmpty("CIAYN_PRESET_DIR") ? qEnvironmentVariable("CIAYN_PRESET_DIR")
                              : selfTest ? tempPresets.filePath(QStringLiteral("presets"))
                                         : QString();
    if (!presetDir.isEmpty() && !QDir::isAbsolutePath(presetDir)) {
        std::fprintf(stderr, "--preset-dir needs an absolute path\n");
        return 2;
    }
    PresetManager presetManager(presetDir);
    PresetManager::setInstance(&presetManager);
    if (!selfTest) {
        // One-time migration of the M14-M16 "preferred preset".
        const QString legacy = settings.takeStoredPreferredPreset();
        if (!legacy.isEmpty())
            presetManager.migratePreferredPreset(legacy);
    }

    CiaynController::Config config;
    config.presetDir = presetManager.directory();
    config.helperPath = helper;
    config.audioBinaryPath = QFileInfo::exists(binary) ? binary : QString();
    if (!testUnits.isEmpty()) {
        config.helperTestArgs << QStringLiteral("--test-units") << testUnits
                              << QStringLiteral("--test-runtime") << testRuntime;
        for (const QString& kv : qEnvironmentVariable("CIAYN_GUI_TEST_ENV").split(QLatin1Char(';'), Qt::SkipEmptyParts))
            config.helperTestArgs << QStringLiteral("--test-env") << kv;
    }
    CiaynController controller(config, &settings);
    CiaynController::setInstance(&controller);
    controller.setStartupHandler([&presetManager](const QString& selection) {
        return presetManager.setStartup(selection).value(QStringLiteral("ok")).toBool();
    });
    controller.setCustomValuesProvider([&presetManager](const QString& selection) {
        return selection.startsWith(QStringLiteral("custom:")) ? presetManager.parametersJson(selection.mid(7))
                                                               : QString();
    });
    controller.setStartupSelection(presetManager.startup());
    QObject::connect(&presetManager, &PresetManager::changed, &controller,
                     [&] { controller.setStartupSelection(presetManager.startup()); });

    // Runtime control (M16): the running engine's socket as ciayn-routing
    // reports it, unless given explicitly.
    EngineControl engineControl{EngineControl::Options{}};
    EngineControl::setInstance(&engineControl);
    const QString controlSocket = parser.isSet(controlSocketOpt) ? parser.value(controlSocketOpt)
                                                                 : qEnvironmentVariable("CIAYN_CONTROL_SOCKET");
    engineControl.setSocketOverride(controlSocket);
    engineControl.attachController(&controller);
    engineControl.setPresetManager(&presetManager);

    QQmlApplicationEngine engine;
    QStringList warnings;
    QObject::connect(&engine, &QQmlApplicationEngine::warnings, &app,
                     [&warnings](const QList<QQmlError>& list) {
                         for (const QQmlError& e : list)
                             warnings << e.toString();
                     });
    QObject::connect(
        &engine, &QQmlApplicationEngine::objectCreationFailed, &app,
        []() { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.loadFromModule("CiAYN.Gui", "Main");
    if (engine.rootObjects().isEmpty())
        return 1;
    QObject* root = engine.rootObjects().constFirst();

    if (selfTest) {
        const int rc = routingTest ? runRoutingSelfTest(root, controller, warnings)
                       : statesTest ? runStatesSelfTest(root, controller, warnings)
                       : controlsTest ? ciayn::gui::runControlsSelfTest(root, controller, engineControl, warnings)
                       : presetsTest
                           ? ciayn::gui::runPresetsSelfTest(root, controller, engineControl, presetManager, warnings)
                       : liveControlsTest
                           ? ciayn::gui::runLiveControlsSelfTest(root, controller, engineControl, warnings)
                       : liveTransferTest
                           ? ciayn::gui::runLiveTransferSelfTest(root, controller, engineControl, presetManager, warnings)
                           : runSelfTest(app, root, controller, &settings, warnings, parser.value(screenshotsOpt));
        settings.sync();
        return rc;
    }
    const int rc = QGuiApplication::exec();
    settings.sync();
    // Routing keeps running after the window closes (only "Stop routing" stops it).
    return rc;
}
