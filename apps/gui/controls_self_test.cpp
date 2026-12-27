// SPDX-License-Identifier: GPL-3.0-or-later
#include "controls_self_test.h"

#include "src/ciayn_controller.h"
#include "src/engine_control.h"
#include "src/preset_manager.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QProcess>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#include <cmath>
#include <csignal>
#include <cstdio>

#include <sys/types.h>

namespace ciayn::gui {

namespace {

void pump(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

template <typename Pred>
bool waitUntil(Pred pred, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (!pred()) {
        if (t.elapsed() > timeoutMs)
            return false;
        pump(20);
    }
    return true;
}

// Finds a named object through QObject children and the visual item tree
// (Repeater delegates are items of the layout, not QObject children).
QObject* find(QObject* from, const QString& name)
{
    if (from == nullptr)
        return nullptr;
    if (QObject* o = from->findChild<QObject*>(name))
        return o;
    QList<QQuickItem*> items;
    if (auto* item = qobject_cast<QQuickItem*>(from))
        items << item;
    else if (auto* w = qobject_cast<QQuickWindow*>(from))
        items << w->contentItem();
    for (QObject* o : from->findChildren<QObject*>())
        if (auto* item = qobject_cast<QQuickItem*>(o))
            items << item;
    while (!items.isEmpty()) {
        QQuickItem* it = items.takeFirst();
        for (QQuickItem* c : it->childItems()) {
            if (c->objectName() == name)
                return c;
            items << c;
        }
    }
    return nullptr;
}

class Driver {
public:
    Driver(QObject* root, CiaynController& controller, EngineControl& engine, const char* tag)
        : root_(root)
        , window_(qobject_cast<QQuickWindow*>(root))
        , controller_(controller)
        , engine_(engine)
        , tag_(tag)
    {
    }

    void log(const QString& text)
    {
        std::printf("[%s] %s\n", tag_, qPrintable(text));
        std::fflush(stdout);
    }
    void fail(const QString& text)
    {
        failures << text;
        log(QStringLiteral("FAIL: ") + text);
    }

    QObject* page(int i)
    {
        root_->setProperty("currentPage", i);
        pump(100);
        return find(root_, QStringLiteral("page%1").arg(i));
    }

    // Keyboard input into a focused item (as a user would type).
    void focus(QObject* item)
    {
        if (window_ != nullptr)
            window_->requestActivate();
        QMetaObject::invokeMethod(item, "forceActiveFocus");
        pump(30);
    }
    void key(int k, const QString& text = {})
    {
        QKeyEvent press(QEvent::KeyPress, k, Qt::NoModifier, text);
        QKeyEvent release(QEvent::KeyRelease, k, Qt::NoModifier, text);
        QCoreApplication::sendEvent(window_, &press);
        QCoreApplication::sendEvent(window_, &release);
    }
    void type(QObject* field, const QString& text)
    {
        focus(field);
        QMetaObject::invokeMethod(field, "selectAll");
        for (const QChar c : text)
            key(c.toUpper().unicode(), QString(c));
        key(Qt::Key_Return);
        pump(30);
    }
    void click(QObject* button)
    {
        QMetaObject::invokeMethod(button, "clicked");
        pump(30);
    }
    // A Switch toggled as by the user: checked flips, then toggled().
    void toggle(QObject* sw)
    {
        sw->setProperty("checked", !sw->property("checked").toBool());
        QMetaObject::invokeMethod(sw, "toggled");
        pump(30);
    }

    QString ui(const QString& id) { return engine_.param(id).value(QStringLiteral("ui")).toString(); }
    bool waitUi(const QString& id, const QString& state, int ms = 8000)
    {
        return waitUntil([&] { return ui(id) == state; }, ms);
    }
    // Loading a preset over unsaved changes asks first (M17): discard them.
    void confirmDiscard()
    {
        QObject* dialog = find(root_, QStringLiteral("presetDiscardDialog"));
        if (dialog != nullptr && waitUntil([&] { return dialog->property("opened").toBool(); }, 1500)) {
            log(QStringLiteral("discard-unsaved prompt shown: discarding"));
            click(find(root_, QStringLiteral("presetDiscardOk")));
        }
    }

    // The marker shown under a control.
    QString markerText(QObject* control)
    {
        QObject* m = find(control, QStringLiteral("marker"));
        return m != nullptr && m->property("visible").toBool() ? m->property("text").toString() : QString();
    }

    // Independent check: ciayn-ctl reads the value from the engine.
    QJsonValue ctlGet(const QString& id)
    {
        QProcess p;
        p.start(qEnvironmentVariable("CIAYN_CTL"),
                {QStringLiteral("--socket"), engine_.socketPath(), QStringLiteral("--json"), QStringLiteral("get"), id});
        if (!p.waitForFinished(10000) || p.exitCode() != 0)
            return {};
        return QJsonDocument::fromJson(p.readAllStandardOutput()).object().value(QStringLiteral("value"));
    }

    QObject* root_;
    QQuickWindow* window_;
    CiaynController& controller_;
    EngineControl& engine_;
    const char* tag_;
    QStringList failures;
};

QList<QObject*> paramControls(QObject* page)
{
    QList<QObject*> out;
    for (QObject* o : page->findChildren<QObject*>())
        if (o->objectName().startsWith(QStringLiteral("param:")))
            out << o;
    return out;
}

// A value inside the engine's range, on its grid, different from `current`.
double probeValue(QObject* control, const QVariantMap& meta, double current)
{
    const double lo = meta.value(QStringLiteral("min")).toDouble();
    const double hi = meta.value(QStringLiteral("max")).toDouble();
    const int places = control->property("places").toInt();
    // Displayed = value x displayScale (v1.1, e.g. %): the grid is in display units.
    const double scale = control->property("displayScale").toDouble() > 0
                             ? control->property("displayScale").toDouble() : 1.0;
    for (double t : {0.3, 0.6, 0.45}) {
        const double k = std::pow(10.0, places) * scale;
        double v = std::round((lo + t * (hi - lo)) * k) / k;
        QVariant snapped;
        QMetaObject::invokeMethod(control, "snap", Q_RETURN_ARG(QVariant, snapped), Q_ARG(QVariant, v));
        v = snapped.toDouble();
        if (std::fabs(v - current) > 1e-9)
            return v;
    }
    return lo;
}

// The M18 transfer UI: file dialogs, background jobs, previews.
class PresetUi {
public:
    PresetUi(Driver& d, QObject* root, PresetManager& presets) : d_(d), root_(root), presets_(presets) {}

    QObject* obj(const QString& name)
    {
        QObject* o = find(root_, name);
        if (o == nullptr)
            d_.fail(QStringLiteral("UI object %1 missing").arg(name));
        return o;
    }
    bool opened(const QString& dialog)
    {
        QObject* o = find(root_, dialog);
        return o != nullptr && waitUntil([&] { return o->property("opened").toBool(); }, 5000);
    }
    bool closed(const QString& dialog)
    {
        QObject* o = find(root_, dialog);
        return o != nullptr && waitUntil([&] { return !o->property("opened").toBool(); }, 5000);
    }
    bool press(const QString& name)
    {
        QObject* b = obj(name);
        if (b == nullptr)
            return false;
        if (!b->property("enabled").toBool() || !b->property("visible").toBool()) {
            d_.fail(QStringLiteral("%1 is not enabled").arg(name));
            return false;
        }
        d_.click(b);
        return true;
    }
    // The button opens the FileDialog; the platform dialog cannot be typed
    // into reliably offscreen, so it is closed and the chosen file handed to
    // the same handler its onAccepted calls.
    bool chooseFile(const QString& button, const QString& dialog, const QString& path)
    {
        if (!press(button))
            return false;
        QObject* fd = obj(dialog);
        if (fd == nullptr || !waitUntil([&] { return fd->property("visible").toBool(); }, 5000)) {
            d_.fail(QStringLiteral("%1 did not open").arg(dialog));
            return false;
        }
        QMetaObject::invokeMethod(fd, "reject");
        pump(50);
        QMetaObject::invokeMethod(obj(QStringLiteral("presetTransfer")), "acceptFile", Q_ARG(QVariant, QVariant(dialog)),
                                  Q_ARG(QVariant, QVariant(QUrl::fromLocalFile(path).toString())));
        pump(50);
        return true;
    }
    QString resultText()
    {
        QObject* r = find(root_, QStringLiteral("presetTransferResult"));
        return r != nullptr ? r->property("text").toString() : QString();
    }
    QString detailsText()
    {
        QObject* r = find(root_, QStringLiteral("presetTransferDetails"));
        return r != nullptr ? r->property("text").toString() : QString();
    }
    bool jobDone(const QString& expect)
    {
        const bool ok = waitUntil([&] { return !presets_.busy() && resultText().contains(expect); }, 30000);
        if (!ok)
            d_.fail(QStringLiteral("expected a result containing '%1', got '%2'").arg(expect, resultText()));
        return ok;
    }
    QVariantMap importPlan() { return dialogPlan(QStringLiteral("presetImportDialog")); }
    QVariantMap restorePlan() { return dialogPlan(QStringLiteral("presetRestoreDialog")); }
    QString idOf(const QString& name)
    {
        for (const QVariant& v : presets_.presets())
            if (v.toMap().value(QStringLiteral("name")).toString() == name)
                return v.toMap().value(QStringLiteral("id")).toString();
        return {};
    }
    // Opens the restore preview of `file` and waits for its plan.
    bool previewRestore(const QString& file)
    {
        if (!chooseFile(QStringLiteral("presetRestore"), QStringLiteral("presetRestoreFile"), file)
            || !opened(QStringLiteral("presetRestoreDialog")))
            return false;
        return waitUntil([&] { return !presets_.busy() && restorePlan().contains(QStringLiteral("verified")); }, 15000);
    }
    // Switches the open restore preview to Replace and waits for the plan.
    bool chooseReplace()
    {
        QObject* dlg = find(root_, QStringLiteral("presetRestoreDialog"));
        find(root_, QStringLiteral("presetRestoreMode"))->setProperty("currentIndex", 1);
        pump(50);
        QMetaObject::invokeMethod(dlg, "refresh");
        return waitUntil([&] { return !presets_.busy() && restorePlan().value(QStringLiteral("mode")).toString() == QStringLiteral("replace"); },
                         15000);
    }
    // Ticks the confirmation (as the checkbox does) and presses Restore.
    void confirmRestore()
    {
        find(root_, QStringLiteral("presetRestoreDialog"))->setProperty("confirmed", true);
        pump(50);
        press(QStringLiteral("presetRestoreOk"));
    }

private:
    QVariantMap dialogPlan(const QString& name)
    {
        QObject* dlg = find(root_, name);
        return dlg != nullptr ? dlg->property("plan").toMap() : QVariantMap();
    }
    Driver& d_;
    QObject* root_;
    PresetManager& presets_;
};

int finish(Driver& d, const QStringList& warnings)
{
    for (const QString& w : warnings)
        d.fail(QStringLiteral("QML warning: ") + w);
    d.log(d.failures.isEmpty() ? QStringLiteral("PASS") : QStringLiteral("FAILED (%1)").arg(d.failures.size()));
    return d.failures.isEmpty() ? 0 : 1;
}

} // namespace

int runControlsSelfTest(QObject* root, CiaynController& controller, EngineControl& engine,
                        const QStringList& warnings)
{
    Driver d(root, controller, engine, "controls");
    if (!waitUntil([&] { return engine.connected() && engine.sampleRate() > 0 && controller.hasStatus(); }, 15000)) {
        d.fail(QStringLiteral("not connected to the engine: %1").arg(engine.connectionText()));
        return finish(d, warnings);
    }
    d.log(QStringLiteral("connected to %1 (instance %2)").arg(engine.socketPath(), engine.instanceId()));
    {
        QQmlEngine* qml = qmlEngine(root);
        auto* qmlEngineControl = qml != nullptr ? qml->singletonInstance<EngineControl*>(
                                     QStringLiteral("CiAYN.Gui"), QStringLiteral("EngineControl")) : nullptr;
        if (qmlEngineControl != &engine)
            d.fail(QStringLiteral("QML's EngineControl singleton is not the application's instance (%1)")
                       .arg(reinterpret_cast<quintptr>(qmlEngineControl), 0, 16));
    }

    // Every parameter control on every effect page, through the keyboard.
    QStringList covered;
    bool cancelledOnce = false;
    for (int pageIndex = 1; pageIndex <= 5; ++pageIndex) {
        QObject* page = d.page(pageIndex);
        if (page == nullptr) {
            d.fail(QStringLiteral("page %1 missing").arg(pageIndex));
            continue;
        }
        for (QObject* control : paramControls(page)) {
            const QString id = control->property("paramId").toString();
            const QVariantMap meta = engine.param(id);
            if (meta.isEmpty()) {
                d.fail(QStringLiteral("%1: no engine metadata").arg(id));
                continue;
            }
            // v1.1 boolean parameter: its switch, toggled twice.
            if (meta.value(QStringLiteral("type")).toString() == QStringLiteral("boolean")) {
                QObject* sw = find(control, QStringLiteral("switch"));
                bool ok = sw != nullptr && sw->property("visible").toBool() && sw->property("enabled").toBool();
                for (int round = 0; ok && round < 2; ++round) {
                    const bool want = !d.ctlGet(id).toBool();
                    d.toggle(sw);
                    ok = d.waitUi(id, QStringLiteral("applied"), 10000) && d.ctlGet(id).toBool() == want
                         && sw->property("checked").toBool() == want;
                }
                if (!ok)
                    d.fail(QStringLiteral("%1: switch missing, disabled or not applied (%2)").arg(id, d.ui(id)));
                else
                    d.log(QStringLiteral("%1: switch toggled on/off, applied (ciayn-ctl: %2)").arg(id).arg(d.ctlGet(id).toBool()));
                covered << id;
                continue;
            }
            // v1.1 parameter with an "off" value: switch it on first.
            if (meta.contains(QStringLiteral("off_value")) && control->property("isOff").toBool()) {
                QObject* sw = find(control, QStringLiteral("offSwitch"));
                const double on = control->property("onDefault").toDouble();
                if (sw == nullptr || !sw->property("enabled").toBool()) {
                    d.fail(QStringLiteral("%1: On switch missing or disabled").arg(id));
                    continue;
                }
                d.toggle(sw);
                if (!d.waitUi(id, QStringLiteral("applied"), 10000) || d.ctlGet(id).toDouble() != on
                    || control->property("isOff").toBool()) {
                    d.fail(QStringLiteral("%1: switching on did not apply %2 (%3)").arg(id).arg(on).arg(d.ui(id)));
                    continue;
                }
                d.log(QStringLiteral("%1: switched on (%2)").arg(id).arg(on));
            }
            QObject* field = find(control, QStringLiteral("field"));
            // A previous control may have started a reconfiguration, which
            // disables every field until it completes: wait for it.
            if (field != nullptr)
                static_cast<void>(waitUntil([&] { return field->property("enabled").toBool(); }, 15000));
            if (field == nullptr || !field->property("enabled").toBool()) {
                d.fail(QStringLiteral("%1: field %2 (control live=%3 known=%4 enabled=%5 connected=%6)")
                           .arg(id, field == nullptr ? QStringLiteral("missing") : QStringLiteral("disabled"))
                           .arg(control->property("live").toBool())
                           .arg(control->property("known").toBool())
                           .arg(meta.value(QStringLiteral("enabled")).toBool())
                           .arg(engine.connected())
                       + QStringLiteral(" p=") + QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(control->property("p").toMap())).toJson(QJsonDocument::Compact)).left(200)
                       + QStringLiteral(" rev=%1").arg(engine.revision()));
                continue;
            }
            const double before = engine.param(id).value(QStringLiteral("engineValue")).toDouble();
            const double v = probeValue(control, meta, before);
            const int places = control->property("places").toInt();
            const double scale = control->property("displayScale").toDouble() > 0
                                     ? control->property("displayScale").toDouble() : 1.0;
            const QString text = QString::number(v * scale, 'f', places);
            d.type(field, text);
            if (meta.value(QStringLiteral("reconfigure")).toBool()) {
                if (!d.waitUi(id, QStringLiteral("staged"), 2000)) {
                    d.fail(QStringLiteral("%1: not staged (%2)").arg(id, d.ui(id)));
                    continue;
                }
                QObject* apply = find(control, QStringLiteral("apply"));
                QObject* dialog = find(root, QStringLiteral("reconfigureDialog"));
                if (apply == nullptr || dialog == nullptr) {
                    d.fail(QStringLiteral("%1: Apply… or the dialog missing").arg(id));
                    continue;
                }
                d.click(apply);
                if (!waitUntil([&] { return dialog->property("opened").toBool(); }, 2000)) {
                    d.fail(QStringLiteral("%1: the confirmation dialog did not open").arg(id));
                    continue;
                }
                if (!cancelledOnce) {
                    // Cancel first: nothing may be sent.
                    cancelledOnce = true;
                    QMetaObject::invokeMethod(dialog, "reject");
                    pump(500);
                    if (d.ui(id) != QStringLiteral("idle") || std::fabs(d.ctlGet(id).toDouble() - before) > 1e-9)
                        d.fail(QStringLiteral("%1: cancel changed something").arg(id));
                    else
                        d.log(QStringLiteral("%1: confirmation cancelled, nothing sent").arg(id));
                    d.type(field, text);
                    d.click(apply);
                    if (!waitUntil([&] { return dialog->property("opened").toBool(); }, 2000)) {
                        d.fail(QStringLiteral("%1: dialog did not reopen").arg(id));
                        continue;
                    }
                }
                QMetaObject::invokeMethod(dialog, "accept");
            }
            if (!d.waitUi(id, QStringLiteral("applied"), 10000)) {
                d.fail(QStringLiteral("%1 = %2: not applied (%3: %4)").arg(id, text, d.ui(id),
                       engine.param(id).value(QStringLiteral("message")).toString()));
                continue;
            }
            const QString marker = d.markerText(control);
            const double got = d.ctlGet(id).toDouble();
            if (!marker.startsWith(QStringLiteral("Applied")) || std::fabs(got - v) > 1e-9 * std::max(1.0, scale))
                d.fail(QStringLiteral("%1: marker \"%2\", ciayn-ctl %3, expected %4").arg(id, marker).arg(got).arg(v));
            else
                d.log(QStringLiteral("%1 = %2 applied (ciayn-ctl: %3; marker: %4)").arg(id, text).arg(got).arg(marker));
            covered << id;
        }
    }

    // v1.1: the effect switch in each page header, off and on again; the
    // engine's state follows; the limiter shows its exact warning while off.
    int switches = 0;
    {
        const char* keys[] = {"equalizer", "clarity", "surround", "reverb", "limiter"};
        const QString warning = QStringLiteral("No peak limiting — output gain and pan are inactive while this "
                                               "effect is disabled.");
        for (int i = 0; i < 5; ++i) {
            const QString key = QString::fromLatin1(keys[i]);
            const QString id = key + QStringLiteral(".enabled");
            QObject* pg = d.page(i + 1);
            QObject* sw = pg != nullptr ? find(pg, QStringLiteral("effectSwitch")) : nullptr;
            if (sw == nullptr || !sw->property("visible").toBool() || !sw->property("enabled").toBool()) {
                d.fail(QStringLiteral("%1: header switch missing or disabled").arg(key));
                continue;
            }
            const auto stageState = [&] {
                return engine.status().value(QStringLiteral("stages")).toMap().value(key).toMap()
                    .value(QStringLiteral("state")).toString();
            };
            d.toggle(sw);
            const bool off = d.waitUi(id, QStringLiteral("applied"), 10000) && d.ctlGet(id).toBool() == false
                             && waitUntil([&] { return stageState() == QStringLiteral("off"); }, 8000)
                             && !sw->property("checked").toBool();
            bool noteOk = true;
            if (key == QStringLiteral("limiter")) {
                QObject* note = find(pg, QStringLiteral("limiterOffNote"));
                QObject* pill = find(pg, QStringLiteral("offWarningPill"));
                QObject* gain = find(pg, QStringLiteral("param:limiter.output_gain_db"));
                noteOk = note != nullptr && note->property("visible").toBool()
                         && note->property("text").toString() == warning && pill != nullptr
                         && pill->property("visible").toBool() && gain != nullptr
                         && gain->property("inactive").toBool();
                d.log(QStringLiteral("limiter off: note \"%1\" visible=%2, warning pill visible=%3")
                          .arg(note != nullptr ? note->property("text").toString() : QStringLiteral("(missing)"))
                          .arg(note != nullptr && note->property("visible").toBool())
                          .arg(pill != nullptr && pill->property("visible").toBool()));
            }
            d.toggle(sw);
            const bool on = d.waitUi(id, QStringLiteral("applied"), 10000) && d.ctlGet(id).toBool() == true
                            && waitUntil([&] { return stageState() == QStringLiteral("on"); }, 8000)
                            && sw->property("checked").toBool();
            bool hidden = true;
            if (key == QStringLiteral("limiter")) {
                QObject* note = find(pg, QStringLiteral("limiterOffNote"));
                hidden = note != nullptr && !note->property("visible").toBool();
            }
            if (!off || !on || !noteOk || !hidden)
                d.fail(QStringLiteral("%1 switch: off %2, on %3, limiter warning %4/%5 (state %6, ui %7)")
                           .arg(key).arg(off).arg(on).arg(noteOk).arg(hidden).arg(stageState(), d.ui(id)));
            else {
                d.log(QStringLiteral("%1 switch: off then on, engine state followed (%2)").arg(key, stageState()));
                ++switches;
            }
        }
    }

    // A slider through the arrow keys.
    {
        QObject* control = find(d.page(5), QStringLiteral("param:limiter.release_ms"));
        QObject* slider = control != nullptr ? find(control, QStringLiteral("slider")) : nullptr;
        if (slider == nullptr) {
            d.fail(QStringLiteral("limiter.release_ms slider missing"));
        } else {
            const double before = d.ctlGet(QStringLiteral("limiter.release_ms")).toDouble();
            d.focus(slider);
            d.key(Qt::Key_Right);
            d.key(Qt::Key_Right);
            if (!d.waitUi(QStringLiteral("limiter.release_ms"), QStringLiteral("applied"))
                || !(d.ctlGet(QStringLiteral("limiter.release_ms")).toDouble() > before))
                d.fail(QStringLiteral("arrow keys on the release slider did not apply a larger value"));
            else
                d.log(QStringLiteral("limiter.release_ms raised with the arrow keys: %1 -> %2")
                          .arg(before).arg(d.ctlGet(QStringLiteral("limiter.release_ms")).toDouble()));
        }
    }

    // Equalizer bands: add, edit by keyboard, remove.
    {
        QObject* page = d.page(1);
        QObject* editor = find(page, QStringLiteral("eqBandEditor"));
        QObject* add = editor != nullptr ? find(editor, QStringLiteral("addBand")) : nullptr;
        const QString bands = QStringLiteral("equalizer.bands");
        if (add == nullptr) {
            d.fail(QStringLiteral("EQ band editor missing"));
        } else {
            d.click(add);
            if (!d.waitUi(bands, QStringLiteral("applied")) || d.ctlGet(bands).toArray().size() != 1) {
                d.fail(QStringLiteral("Add band not applied"));
            } else {
                d.log(QStringLiteral("band added: %1").arg(QString::fromUtf8(
                          QJsonDocument(d.ctlGet(bands).toArray()).toJson(QJsonDocument::Compact))));
                pump(200);
                QObject* band = find(editor, QStringLiteral("band0"));
                QObject* gain = band != nullptr ? find(band, QStringLiteral("gain")) : nullptr;
                QObject* field = gain != nullptr ? find(gain, QStringLiteral("field")) : nullptr;
                if (field == nullptr) {
                    d.fail(QStringLiteral("band 1 gain field missing"));
                } else {
                    d.type(field, QStringLiteral("6"));
                    const QJsonArray got = d.ctlGet(bands).toArray();
                    if (!d.waitUi(bands, QStringLiteral("applied"))
                        || d.ctlGet(bands).toArray().at(0).toObject().value(QStringLiteral("gain_db")).toDouble() != 6.0)
                        d.fail(QStringLiteral("band gain 6 dB not applied"));
                    else
                        d.log(QStringLiteral("band 1 gain = 6 dB applied"));
                    Q_UNUSED(got);
                }
                QObject* remove = band != nullptr ? find(band, QStringLiteral("remove")) : nullptr;
                if (remove == nullptr) {
                    d.fail(QStringLiteral("Remove button missing"));
                } else {
                    d.click(remove);
                    if (!waitUntil([&] { return d.ui(bands) == QStringLiteral("applied") && d.ctlGet(bands).toArray().isEmpty(); }, 8000))
                        d.fail(QStringLiteral("Remove band not applied"));
                    else
                        d.log(QStringLiteral("band removed: flat again"));
                }
            }
        }
    }

    // Preset: live load through the Dashboard tile, confirmed in the dialog.
    {
        QObject* dash = d.page(0);
        QObject* tile = find(dash, QStringLiteral("presetLoad_demo"));
        QObject* dialog = find(root, QStringLiteral("reconfigureDialog"));
        if (tile == nullptr || dialog == nullptr) {
            d.fail(QStringLiteral("preset tile or dialog missing"));
        } else {
            d.click(tile);
            d.confirmDiscard();
            if (!waitUntil([&] { return dialog->property("opened").toBool(); }, 5000)) {
                d.fail(QStringLiteral("preset confirmation dialog did not open"));
            } else {
                QMetaObject::invokeMethod(dialog, "accept");
                if (!waitUntil([&] { return engine.preset() == QStringLiteral("demo") && engine.settled(); }, 10000))
                    d.fail(QStringLiteral("preset demo not loaded"));
                else
                    d.log(QStringLiteral("preset demo loaded live: %1; notice: %2")
                              .arg(engine.presetText(), engine.notice()));
                if (!waitUntil([&] { return controller.displayedPreset() == QStringLiteral("demo"); }, 5000))
                    d.fail(QStringLiteral("the pages do not show the demo preset"));
            }
        }
    }

    // The engine goes away: banner, controls disabled.
    const qint64 simPid = qEnvironmentVariableIntValue("CIAYN_TEST_SIM_PID");
    if (simPid > 0) {
        ::kill(static_cast<pid_t>(simPid), SIGTERM);
        QObject* banner = find(root, QStringLiteral("engineBanner"));
        QObject* control = find(d.page(5), QStringLiteral("param:limiter.ceiling_db"));
        QObject* field = control != nullptr ? find(control, QStringLiteral("field")) : nullptr;
        const bool shown = waitUntil([&] { return banner != nullptr && banner->property("visible").toBool(); }, 8000);
        if (!shown || field == nullptr || field->property("enabled").toBool())
            d.fail(QStringLiteral("after the engine stopped: banner %1, controls %2")
                       .arg(shown ? QStringLiteral("shown") : QStringLiteral("NOT shown"),
                            field != nullptr && field->property("enabled").toBool() ? QStringLiteral("ENABLED")
                                                                                    : QStringLiteral("disabled")));
        else
            d.log(QStringLiteral("engine stopped: banner shown, controls disabled; marker: %1").arg(d.markerText(control)));
    }

    d.log(QStringLiteral("controls covered: %1, effect switches: %2").arg(covered.size()).arg(switches));
    // Every parameter but equalizer.bands (above) and the five effect
    // switches (in the page headers, above).
    if (covered.size() != 26)
        d.fail(QStringLiteral("expected 26 parameter controls, covered %1: %2").arg(covered.size()).arg(covered.join(QLatin1Char(' '))));
    if (switches != 5)
        d.fail(QStringLiteral("expected 5 effect switches, %1 passed").arg(switches));
    return finish(d, warnings);
}

int runLiveControlsSelfTest(QObject* root, CiaynController& controller, EngineControl& engine,
                            const QStringList& warnings)
{
    Driver d(root, controller, engine, "live-controls");
    const int holdMs = qEnvironmentVariableIsEmpty("CIAYN_LIVE_HOLD_MS") ? 4000
                                                                         : qEnvironmentVariableIntValue("CIAYN_LIVE_HOLD_MS");
    if (!waitUntil([&] { return engine.connected() && engine.sampleRate() > 0; }, 20000)) {
        d.fail(QStringLiteral("not connected to the engine: %1").arg(engine.connectionText()));
        return finish(d, warnings);
    }
    QObject* dialog = find(root, QStringLiteral("reconfigureDialog"));
    // One step: type a value into a control on a page, confirm if needed,
    // wait for Applied, report the engine's figures, hold for measurement.
    const auto step = [&](const QString& name, int page, const QString& id, const QString& text) {
        QObject* control = find(d.page(page), QStringLiteral("param:") + id);
        QObject* field = control != nullptr ? find(control, QStringLiteral("field")) : nullptr;
        if (field == nullptr) {
            d.fail(QStringLiteral("%1: control missing").arg(id));
            return false;
        }
        d.type(field, text);
        if (engine.param(id).value(QStringLiteral("reconfigure")).toBool()) {
            d.click(find(control, QStringLiteral("apply")));
            if (!waitUntil([&] { return dialog->property("opened").toBool(); }, 3000)) {
                d.fail(QStringLiteral("%1: no confirmation dialog").arg(id));
                return false;
            }
            QMetaObject::invokeMethod(dialog, "accept");
        }
        if (!d.waitUi(id, QStringLiteral("applied"), 15000)) {
            d.fail(QStringLiteral("%1 = %2 not applied: %3").arg(id, text,
                   engine.param(id).value(QStringLiteral("message")).toString()));
            return false;
        }
        pump(300);
        d.log(QStringLiteral("state %1 %2=%3 latency=%4 marker=\"%5\" notice=\"%6\"")
                  .arg(name, id, text)
                  .arg(engine.latencySamples())
                  .arg(d.markerText(control), engine.notice()));
        pump(holdMs);
        return true;
    };
    // EQ through the band editor: Add band (1 kHz, 0 dB, 1 octave), gain
    // typed in, then Remove.
    const auto eqBand = [&]() {
        const QString id = QStringLiteral("equalizer.bands");
        QObject* editor = find(d.page(1), QStringLiteral("eqBandEditor"));
        QObject* add = editor != nullptr ? find(editor, QStringLiteral("addBand")) : nullptr;
        if (add == nullptr) {
            d.fail(QStringLiteral("band editor missing"));
            return false;
        }
        d.click(add);
        if (!d.waitUi(id, QStringLiteral("applied"), 15000)) {
            d.fail(QStringLiteral("Add band not applied"));
            return false;
        }
        pump(200);
        QObject* band = find(editor, QStringLiteral("band0"));
        QObject* gain = band != nullptr ? find(band, QStringLiteral("gain")) : nullptr;
        QObject* field = gain != nullptr ? find(gain, QStringLiteral("field")) : nullptr;
        if (field == nullptr) {
            d.fail(QStringLiteral("band gain field missing"));
            return false;
        }
        d.type(field, QStringLiteral("6"));
        if (!d.waitUi(id, QStringLiteral("applied"), 15000)) {
            d.fail(QStringLiteral("band gain not applied"));
            return false;
        }
        pump(300);
        d.log(QStringLiteral("state eq-1k %1=%2").arg(id, QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(
                  engine.param(id).value(QStringLiteral("engineValue")).toList())).toJson(QJsonDocument::Compact))));
        pump(holdMs);
        d.click(find(band, QStringLiteral("remove")));
        if (!waitUntil([&] { return d.ui(id) == QStringLiteral("applied")
                                    && engine.param(id).value(QStringLiteral("engineValue")).toList().isEmpty(); }, 15000)) {
            d.fail(QStringLiteral("Remove band not applied"));
            return false;
        }
        pump(300);
        d.log(QStringLiteral("state eq-flat %1=[]").arg(id));
        pump(holdMs);
        return true;
    };

    // v1.1: a switch (an effect's header switch or a boolean parameter's
    // switch) set through the UI, then held like a step.
    const auto switchStep = [&](const QString& name, int page, const QString& id, bool want) {
        QObject* pg = d.page(page);
        QObject* sw = nullptr;
        if (id.endsWith(QStringLiteral(".enabled"))) {
            sw = find(pg, QStringLiteral("effectSwitch"));
        } else {
            QObject* control = find(pg, QStringLiteral("param:") + id);
            sw = control != nullptr ? find(control, QStringLiteral("switch")) : nullptr;
        }
        if (sw == nullptr) {
            d.fail(QStringLiteral("%1: switch missing").arg(id));
            return false;
        }
        if (sw->property("checked").toBool() != want)
            d.toggle(sw);
        if (!d.waitUi(id, QStringLiteral("applied"), 15000)) {
            d.fail(QStringLiteral("%1 = %2 not applied").arg(id).arg(want));
            return false;
        }
        pump(300);
        d.log(QStringLiteral("state %1 %2=%3 latency=%4").arg(name, id, want ? QStringLiteral("on") : QStringLiteral("off"))
                  .arg(engine.latencySamples()));
        pump(holdMs);
        return true;
    };

    d.log(QStringLiteral("state ready instance=%1 preset=%2 latency=%3")
              .arg(engine.instanceId(), engine.preset()).arg(engine.latencySamples()));
    pump(holdMs);
    bool ok = step(QStringLiteral("ceiling"), 5, QStringLiteral("limiter.ceiling_db"), QStringLiteral("-10"));
    ok = ok && step(QStringLiteral("ceiling-back"), 5, QStringLiteral("limiter.ceiling_db"), QStringLiteral("-1"));
    ok = ok && eqBand();
    ok = ok && step(QStringLiteral("width0"), 3, QStringLiteral("surround.width"), QStringLiteral("0"));
    ok = ok && step(QStringLiteral("width1"), 3, QStringLiteral("surround.width"), QStringLiteral("1"));
    ok = ok && step(QStringLiteral("wet"), 4, QStringLiteral("reverb.wet"), QStringLiteral("0.3"));
    ok = ok && step(QStringLiteral("dry-wet0"), 4, QStringLiteral("reverb.wet"), QStringLiteral("0"));
    // v1.1: limiter output gain, limiter switch, surround reverse.
    ok = ok && step(QStringLiteral("lim-gain12"), 5, QStringLiteral("limiter.output_gain_db"), QStringLiteral("12"));
    ok = ok && switchStep(QStringLiteral("lim-off"), 5, QStringLiteral("limiter.enabled"), false);
    ok = ok && switchStep(QStringLiteral("lim-on"), 5, QStringLiteral("limiter.enabled"), true);
    ok = ok && step(QStringLiteral("lim-gain0"), 5, QStringLiteral("limiter.output_gain_db"), QStringLiteral("0"));
    ok = ok && switchStep(QStringLiteral("reverse"), 3, QStringLiteral("surround.reverse"), true);
    ok = ok && switchStep(QStringLiteral("reverse-off"), 3, QStringLiteral("surround.reverse"), false);
    ok = ok && step(QStringLiteral("lookahead"), 5, QStringLiteral("limiter.lookahead_ms"), QStringLiteral("2"));
    if (ok) {
        // Preset through the Dashboard tile (confirmation: needs a reconfiguration).
        QObject* tile = find(d.page(0), QStringLiteral("presetLoad_demo"));
        d.click(tile);
        d.confirmDiscard();
        if (!waitUntil([&] { return dialog->property("opened").toBool(); }, 5000)) {
            d.fail(QStringLiteral("preset dialog did not open"));
        } else {
            QMetaObject::invokeMethod(dialog, "accept");
            if (!waitUntil([&] { return engine.preset() == QStringLiteral("demo") && engine.settled(); }, 15000))
                d.fail(QStringLiteral("demo preset not loaded"));
            else {
                pump(300);
                d.log(QStringLiteral("state preset preset=demo latency=%1 notice=\"%2\"")
                          .arg(engine.latencySamples()).arg(engine.notice()));
                pump(holdMs);
            }
        }
    }
    d.log(QStringLiteral("done"));
    return finish(d, warnings);
}

// ---------------------------------------------------------------- presets (M17)

int runPresetsSelfTest(QObject* root, CiaynController& controller, EngineControl& engine, PresetManager& presets,
                       const QStringList& warnings)
{
    Driver d(root, controller, engine, "presets");
    if (!waitUntil([&] { return engine.connected() && engine.sampleRate() > 0 && controller.hasStatus(); }, 15000)) {
        d.fail(QStringLiteral("not connected to the engine: %1").arg(engine.connectionText()));
        return finish(d, warnings);
    }
    d.log(QStringLiteral("connected; preset directory %1").arg(presets.directory()));
    QObject* dash = d.page(0);
    const auto obj = [&](const QString& name) {
        QObject* o = find(root, name);
        if (o == nullptr)
            d.fail(QStringLiteral("UI object %1 missing").arg(name));
        return o;
    };
    const auto opened = [&](const QString& dialog) {
        QObject* o = find(root, dialog);
        return o != nullptr && waitUntil([&] { return o->property("opened").toBool(); }, 5000);
    };
    const auto closed = [&](const QString& dialog) {
        QObject* o = find(root, dialog);
        return o != nullptr && waitUntil([&] { return !o->property("opened").toBool(); }, 5000);
    };
    const auto press = [&](const QString& name) {
        QObject* b = obj(name);
        if (b == nullptr)
            return false;
        if (!b->property("enabled").toBool() || !b->property("visible").toBool()) {
            d.fail(QStringLiteral("%1 is not enabled").arg(name));
            return false;
        }
        d.click(b);
        return true;
    };
    const auto setLive = [&](const QString& id, const QVariant& v) {
        engine.setValue(id, v);
        return waitUntil([&] { return engine.settled() && d.ui(id) == QStringLiteral("applied"); }, 8000);
    };
    // "modified" comes from the status poll, "applied" from the ticket: the
    // flag can follow one poll after the value is applied. Wait for it
    // (bounded) before the steps that depend on it.
    const auto setLiveModified = [&](const QString& id, const QVariant& v) {
        return setLive(id, v) && waitUntil([&] { return engine.presetModified(); }, 5000);
    };
    const auto idOf = [&](const QString& name) {
        for (const QVariant& v : presets.presets())
            if (v.toMap().value(QStringLiteral("name")).toString() == name)
                return v.toMap().value(QStringLiteral("id")).toString();
        return QString();
    };
    const auto fileValue = [&](const QString& id, const QString& param) {
        return presets.read(id).value(QStringLiteral("parameters")).toMap().value(param);
    };
    const auto engineValues = [&] {
        QVariantMap m;
        for (const QString& id : engine.parameterIds())
            m.insert(id, engine.param(id).value(QStringLiteral("engineValue")));
        return m;
    };
    const auto reconfigures = [&] {
        return engine.status().value(QStringLiteral("reconfigure")).toMap().value(QStringLiteral("count")).toInt();
    };
    const auto nameDialog = [&](const QString& button, const QString& name) {
        if (!press(button) || !opened(QStringLiteral("presetNameDialog")))
            return false;
        d.type(obj(QStringLiteral("presetNameField")), name);   // Return submits
        return closed(QStringLiteral("presetNameDialog"));
    };

    if (find(dash, QStringLiteral("presetRow_neutral")) == nullptr || find(dash, QStringLiteral("presetRow_demo")) == nullptr)
        d.fail(QStringLiteral("factory rows missing"));

    // 1. Save As: the engine adopts the new preset.
    if (!setLiveModified(QStringLiteral("limiter.ceiling_db"), -4.0) || !engine.presetModified())
        d.fail(QStringLiteral("live edit before Save As not applied / not modified"));
    if (!nameDialog(QStringLiteral("presetSaveAs"), QStringLiteral("Quiet")))
        d.fail(QStringLiteral("Save As dialog did not complete"));
    const QString quiet = idOf(QStringLiteral("Quiet"));
    if (!waitUntil([&] { return engine.presetSource() == QStringLiteral("custom") && engine.presetId() == quiet
                                && !engine.presetModified(); }, 5000)
        || fileValue(quiet, QStringLiteral("limiter.ceiling_db")).toDouble() != -4.0)
        d.fail(QStringLiteral("Save As: engine %1 / %2, file ceiling %3")
                   .arg(engine.presetText(), engine.presetId(), fileValue(quiet, QStringLiteral("limiter.ceiling_db")).toString()));
    else
        d.log(QStringLiteral("save as: '%1' adopted (%2)").arg(engine.presetText(), quiet));
    if (d.ctlGet(QStringLiteral("limiter.ceiling_db")).toDouble() != -4.0)
        d.fail(QStringLiteral("ciayn-ctl does not confirm the saved ceiling"));

    // 2. Edit -> modified -> Update.
    setLiveModified(QStringLiteral("surround.width"), 0.5);
    if (!engine.presetModified())
        d.fail(QStringLiteral("edit after save: not modified"));
    if (press(QStringLiteral("presetUpdate")) && opened(QStringLiteral("presetUpdateDialog"))) {
        press(QStringLiteral("presetUpdateOk"));
        if (!waitUntil([&] { return !engine.presetModified() && engine.presetRevision() == 2; }, 5000)
            || fileValue(quiet, QStringLiteral("surround.width")).toDouble() != 0.5)
            d.fail(QStringLiteral("Update: revision %1, modified %2").arg(engine.presetRevision()).arg(engine.presetModified()));
        else
            d.log(QStringLiteral("update: revision 2, not modified"));
    } else {
        d.fail(QStringLiteral("Update dialog did not open"));
    }

    // 3. Update with a stale revision (the file changed meanwhile, e.g. CLI).
    {
        QVariantMap v = presets.read(quiet).value(QStringLiteral("parameters")).toMap();
        presets.updatePreset(quiet, 2, v);   // revision 3 on disk
        setLiveModified(QStringLiteral("surround.width"), 0.6);
        press(QStringLiteral("presetUpdate"));
        if (opened(QStringLiteral("presetUpdateDialog")))
            press(QStringLiteral("presetUpdateOk"));
        QObject* msg = obj(QStringLiteral("presetMessage"));
        if (!waitUntil([&] { return msg != nullptr && msg->property("text").toString().contains(QStringLiteral("revision")); }, 3000)
            || fileValue(quiet, QStringLiteral("surround.width")).toDouble() != 0.5 || !engine.presetModified())
            d.fail(QStringLiteral("stale Update not refused: %1").arg(msg != nullptr ? msg->property("text").toString() : QString()));
        else
            d.log(QStringLiteral("stale update refused: %1").arg(msg->property("text").toString()));
    }

    // 4. Duplicate a factory preset.
    if (!nameDialog(QStringLiteral("presetDuplicate_demo"), QStringLiteral("Demo copy")) || idOf(QStringLiteral("Demo copy")).isEmpty())
        d.fail(QStringLiteral("Duplicate of demo failed"));
    const QString demoCopy = idOf(QStringLiteral("Demo copy"));

    // 5. Load a preset that needs a reconfiguration: discard prompt, then
    //    cancel (nothing sent), then confirm.
    {
        const int before = reconfigures();
        press(QStringLiteral("presetLoad_") + demoCopy);
        if (!opened(QStringLiteral("presetDiscardDialog"))) {
            d.fail(QStringLiteral("no discard prompt while modified"));
        } else {
            press(QStringLiteral("presetDiscardOk"));
            if (!opened(QStringLiteral("reconfigureDialog"))) {
                d.fail(QStringLiteral("reconfigure dialog did not open for Demo copy"));
            } else {
                press(QStringLiteral("reconfigureCancel"));
                pump(500);
                if (engine.presetId() != quiet || reconfigures() != before)
                    d.fail(QStringLiteral("cancelled load changed the engine"));
                press(QStringLiteral("presetLoad_") + demoCopy);
                if (opened(QStringLiteral("presetDiscardDialog")))
                    press(QStringLiteral("presetDiscardOk"));
                if (opened(QStringLiteral("reconfigureDialog")))
                    press(QStringLiteral("reconfigureApply"));
                if (!waitUntil([&] { return engine.presetId() == demoCopy && engine.settled() && !engine.presetModified(); }, 10000)
                    || reconfigures() != before + 1)
                    d.fail(QStringLiteral("Demo copy not loaded (%1, reconfigures %2)").arg(engine.presetText()).arg(reconfigures() - before));
                else
                    d.log(QStringLiteral("loaded '%1' with one reconfiguration").arg(engine.presetText()));
            }
        }
    }

    // 6. Live custom load (EQ + live values only): no reconfiguration.
    QString liveId;
    {
        QVariantMap v = presets.read(demoCopy).value(QStringLiteral("parameters")).toMap();
        v.insert(QStringLiteral("limiter.ceiling_db"), -6.0);
        v.insert(QStringLiteral("surround.width"), 0.8);
        v.insert(QStringLiteral("equalizer.bands"),
                 QVariantList{QVariantMap{{QStringLiteral("frequency_hz"), 1000.0}, {QStringLiteral("gain_db"), 4.0},
                                          {QStringLiteral("bandwidth_octaves"), 1.0}}});
        liveId = presets.createPreset(QStringLiteral("Live one"), {}, v).value(QStringLiteral("id")).toString();
        const int before = reconfigures();
        press(QStringLiteral("presetLoad_") + liveId);
        if (!waitUntil([&] { return engine.presetId() == liveId && engine.settled(); }, 10000) || reconfigures() != before
            || d.ctlGet(QStringLiteral("limiter.ceiling_db")).toDouble() != -6.0
            || d.ctlGet(QStringLiteral("surround.width")).toDouble() != 0.8)
            d.fail(QStringLiteral("live custom load failed (%1)").arg(engine.presetText()));
        else
            d.log(QStringLiteral("live load of 'Live one': no reconfiguration; ciayn-ctl confirms the values"));
    }

    // 7. Rename the active preset: the engine's name follows.
    if (!nameDialog(QStringLiteral("presetRename_") + liveId, QStringLiteral("Live renamed"))
        || !waitUntil([&] { return engine.preset() == QStringLiteral("Live renamed"); }, 5000))
        d.fail(QStringLiteral("rename of the active preset: engine shows %1").arg(engine.preset()));

    // 8. Set as startup.
    press(QStringLiteral("presetStartup_") + quiet);
    if (presets.startup() != QStringLiteral("custom:") + quiet
        || !find(dash, QStringLiteral("presetStartupMark_") + quiet)->property("visible").toBool())
        d.fail(QStringLiteral("Set as startup: %1").arg(presets.startup()));

    // 9. Delete, cancelled: nothing changes.
    press(QStringLiteral("presetDelete_") + quiet);
    if (opened(QStringLiteral("presetDeleteDialog"))) {
        press(QStringLiteral("presetDeleteCancel"));
        closed(QStringLiteral("presetDeleteDialog"));
    }
    if (!presets.exists(quiet) || presets.startup() != QStringLiteral("custom:") + quiet)
        d.fail(QStringLiteral("cancelled delete changed something"));

    // 10. Delete the active preset (not startup): unsaved, sound kept.
    {
        const QVariantMap before = engineValues();
        const int tickets = engine.status().value(QStringLiteral("tickets")).toMap().value(QStringLiteral("issued")).toInt();
        press(QStringLiteral("presetDelete_") + liveId);
        if (opened(QStringLiteral("presetDeleteDialog"))) {
            if (find(root, QStringLiteral("presetReplacement"))->property("visible").toBool())
                d.fail(QStringLiteral("replacement selector shown for a non-startup preset"));
            press(QStringLiteral("presetDeleteOk"));
        }
        const bool ok = waitUntil([&] { return engine.presetSource() == QStringLiteral("unsaved"); }, 5000);
        pump(300);
        const QVariantMap after = engineValues();
        const int ticketsAfter = engine.status().value(QStringLiteral("tickets")).toMap().value(QStringLiteral("issued")).toInt();
        if (!ok || engine.detachedFrom().value(QStringLiteral("name")).toString() != QStringLiteral("Live renamed")
            || !engine.presetModified() || before != after || ticketsAfter != tickets || presets.exists(liveId)
            || presets.startup() != QStringLiteral("custom:") + quiet)
            d.fail(QStringLiteral("delete active: %1, values same %2, tickets %3->%4")
                       .arg(engine.presetText()).arg(before == after).arg(tickets).arg(ticketsAfter));
        else
            d.log(QStringLiteral("delete active: '%1', values and tickets unchanged").arg(engine.presetText()));
        if (find(root, QStringLiteral("presetUpdate"))->property("enabled").toBool()
            || !find(root, QStringLiteral("presetSaveAs"))->property("enabled").toBool()
            || !find(root, QStringLiteral("presetActiveText"))->property("text").toString().contains(QStringLiteral("Unsaved")))
            d.fail(QStringLiteral("unsaved state: Update must be disabled, Save as enabled, text shows Unsaved"));
    }

    // 11. Delete the startup preset (not active), replacement: Demo copy.
    press(QStringLiteral("presetDelete_") + quiet);
    if (opened(QStringLiteral("presetDeleteDialog"))) {
        QObject* box = find(root, QStringLiteral("presetReplacement"));
        if (box == nullptr || !box->property("visible").toBool()) {
            d.fail(QStringLiteral("no replacement selector for the startup preset"));
        } else {
            const QVariantList reps = find(root, QStringLiteral("presetDeleteDialog"))->property("replacements").toList();
            for (int i = 0; i < reps.size(); ++i)
                if (reps[i].toMap().value(QStringLiteral("selection")).toString() == QStringLiteral("custom:") + demoCopy)
                    box->setProperty("currentIndex", i);
            press(QStringLiteral("presetDeleteOk"));
        }
    }
    if (!waitUntil([&] { return !presets.exists(quiet); }, 3000) || presets.startup() != QStringLiteral("custom:") + demoCopy
        || !find(dash, QStringLiteral("presetStartupMark_") + demoCopy)->property("visible").toBool()
        || engine.presetSource() != QStringLiteral("unsaved"))
        d.fail(QStringLiteral("delete startup: startup %1").arg(presets.startup()));
    else
        d.log(QStringLiteral("delete startup: startup moved to Demo copy"));

    // 12. Active and startup: load Demo copy, delete it with replacement Neutral.
    press(QStringLiteral("presetLoad_") + demoCopy);
    if (opened(QStringLiteral("presetDiscardDialog")))
        press(QStringLiteral("presetDiscardOk"));
    if (find(root, QStringLiteral("reconfigureDialog"))->property("opened").toBool()
        || opened(QStringLiteral("reconfigureDialog")))
        press(QStringLiteral("reconfigureApply"));
    if (!waitUntil([&] { return engine.presetId() == demoCopy && engine.settled(); }, 10000))
        d.fail(QStringLiteral("Demo copy not loaded again (%1)").arg(engine.presetText()));
    {
        const QVariantMap before = engineValues();
        press(QStringLiteral("presetDelete_") + demoCopy);
        if (opened(QStringLiteral("presetDeleteDialog"))) {
            find(root, QStringLiteral("presetReplacement"))->setProperty("currentIndex", 0);   // Neutral
            press(QStringLiteral("presetDeleteOk"));
        }
        if (!waitUntil([&] { return engine.presetSource() == QStringLiteral("unsaved"); }, 5000)
            || presets.startup() != QStringLiteral("neutral") || presets.exists(demoCopy) || engineValues() != before
            || !find(dash, QStringLiteral("presetStartupMark_neutral"))->property("visible").toBool())
            d.fail(QStringLiteral("delete active+startup: %1, startup %2").arg(engine.presetText(), presets.startup()));
        else
            d.log(QStringLiteral("delete active+startup: '%1', startup neutral").arg(engine.presetText()));
    }

    // 13. A failing delete (injected): error shown, nothing changed.
    {
        const QString keep = presets.duplicatePreset(QStringLiteral("neutral"), QStringLiteral("Sticky")).value(QStringLiteral("id")).toString();
        presets.faults().fail_unlink = true;
        const QString identity = engine.presetText();
        press(QStringLiteral("presetDelete_") + keep);
        if (opened(QStringLiteral("presetDeleteDialog")))
            press(QStringLiteral("presetDeleteOk"));
        QObject* err = find(root, QStringLiteral("presetDeleteError"));
        const bool shown = waitUntil([&] { return err != nullptr && !err->property("text").toString().isEmpty(); }, 3000);
        presets.faults() = {};
        if (opened(QStringLiteral("presetDeleteDialog")))
            press(QStringLiteral("presetDeleteCancel"));
        if (!shown || !presets.exists(keep) || engine.presetText() != identity)
            d.fail(QStringLiteral("injected delete failure: error shown %1, preset kept %2").arg(shown).arg(presets.exists(keep)));
        else
            d.log(QStringLiteral("injected delete failure reported: %1").arg(err->property("text").toString()));

        // 14. Deleted behind the GUI's back (CLI): the GUI / engine detach.
        press(QStringLiteral("presetLoad_") + keep);
        if (opened(QStringLiteral("presetDiscardDialog")))
            press(QStringLiteral("presetDiscardOk"));
        if (opened(QStringLiteral("reconfigureDialog")))
            press(QStringLiteral("reconfigureApply"));
        if (!waitUntil([&] { return engine.presetId() == keep && engine.settled(); }, 10000))
            d.fail(QStringLiteral("Sticky not loaded (%1)").arg(engine.presetText()));
        presets.removePreset(keep, 0, QString());
        if (!waitUntil([&] { return engine.presetSource() == QStringLiteral("unsaved"); }, 5000))
            d.fail(QStringLiteral("external delete: engine still shows %1").arg(engine.presetText()));
        else
            d.log(QStringLiteral("external delete detected: %1 (%2)")
                      .arg(engine.presetText(), engine.detachedFrom().value(QStringLiteral("reason")).toString()));
    }

    // ---------------------------------------------------------------- M18
    // Export, import, backup and restore through the real dialogs. File
    // choice: the button opens the FileDialog, the test sets selectedFile
    // and accepts (as a user picking a file would).
    const QString work = QFileInfo(presets.directory()).path() + QStringLiteral("/transfer");
    QDir().mkpath(work);
    PresetUi ui(d, root, presets);

    // 15. Export a custom preset.
    QVariantMap portableValues = presets.read(QStringLiteral("neutral")).value(QStringLiteral("parameters")).toMap();
    if (portableValues.isEmpty()) {
        for (const QString& id : engine.parameterIds())
            portableValues.insert(id, engine.param(id).value(QStringLiteral("engineValue")));
    }
    portableValues.insert(QStringLiteral("limiter.ceiling_db"), -7.0);
    const QString portable = presets.createPreset(QStringLiteral("Portable"), QStringLiteral("travels"), portableValues)
                                 .value(QStringLiteral("id")).toString();
    if (portable.isEmpty())
        d.fail(QStringLiteral("could not create Portable"));
    const QString exported = work + QStringLiteral("/Portable.ciayn-preset.json");
    if (ui.chooseFile(QStringLiteral("presetExport_") + portable, QStringLiteral("presetExportFile"), exported)
        && ui.jobDone(QStringLiteral("Exported")) && QFileInfo::exists(exported))
        d.log(QStringLiteral("export: %1").arg(ui.resultText()));
    else
        d.fail(QStringLiteral("export: file %1 missing").arg(exported));

    // 16. Import preview: Cancel changes nothing; Import restores the same id.
    presets.removePreset(portable, 0, QString());
    if (ui.chooseFile(QStringLiteral("presetImport"), QStringLiteral("presetImportFile"), exported)
        && opened(QStringLiteral("presetImportDialog"))) {
        waitUntil([&] { return !ui.importPlan().isEmpty() && !presets.busy(); }, 5000);
        if (ui.importPlan().value(QStringLiteral("status")).toString() != QStringLiteral("ready"))
            d.fail(QStringLiteral("import preview: status %1").arg(ui.importPlan().value(QStringLiteral("status")).toString()));
        press(QStringLiteral("presetImportCancel"));
        closed(QStringLiteral("presetImportDialog"));
        pump(300);
        if (presets.exists(portable))
            d.fail(QStringLiteral("cancelled import wrote a preset"));
    } else {
        d.fail(QStringLiteral("import preview dialog did not open"));
    }
    if (ui.chooseFile(QStringLiteral("presetImport"), QStringLiteral("presetImportFile"), exported)
        && opened(QStringLiteral("presetImportDialog"))) {
        waitUntil([&] { return ui.importPlan().value(QStringLiteral("status")).toString() == QStringLiteral("ready") && !presets.busy(); }, 5000);
        press(QStringLiteral("presetImportOk"));
        if (ui.jobDone(QStringLiteral("Imported")) && presets.exists(portable)
            && fileValue(portable, QStringLiteral("limiter.ceiling_db")).toDouble() == -7.0)
            d.log(QStringLiteral("import: %1 (same id %2)").arg(ui.resultText(), portable.left(8)));
        else
            d.fail(QStringLiteral("import did not recreate Portable"));
    }

    // 17. The same file again: already present, nothing written.
    if (ui.chooseFile(QStringLiteral("presetImport"), QStringLiteral("presetImportFile"), exported)
        && opened(QStringLiteral("presetImportDialog"))) {
        waitUntil([&] { return !presets.busy() && ui.importPlan().value(QStringLiteral("status")).toString() == QStringLiteral("already_present"); }, 5000);
        if (ui.importPlan().value(QStringLiteral("status")).toString() != QStringLiteral("already_present")
            || obj(QStringLiteral("presetImportOk"))->property("text").toString() != QStringLiteral("Close"))
            d.fail(QStringLiteral("re-import: status %1").arg(ui.importPlan().value(QStringLiteral("status")).toString()));
        else
            d.log(QStringLiteral("re-import: already present"));
        press(QStringLiteral("presetImportOk"));
        closed(QStringLiteral("presetImportDialog"));
    }

    // 18. Name conflict: a different "Portable" exists; imported renamed.
    {
        presets.removePreset(portable, 0, QString());
        QVariantMap other = portableValues;
        other.insert(QStringLiteral("limiter.ceiling_db"), -3.0);
        const QString local = presets.createPreset(QStringLiteral("Portable"), {}, other).value(QStringLiteral("id")).toString();
        if (ui.chooseFile(QStringLiteral("presetImport"), QStringLiteral("presetImportFile"), exported)
            && opened(QStringLiteral("presetImportDialog"))) {
            waitUntil([&] { return !presets.busy() && ui.importPlan().value(QStringLiteral("status")).toString() == QStringLiteral("conflict"); }, 5000);
            QObject* field = find(root, QStringLiteral("presetImportName"));
            if (field == nullptr || !field->property("visible").toBool())
                d.fail(QStringLiteral("name conflict: no name field"));
            press(QStringLiteral("presetImportOk"));
            ui.jobDone(QStringLiteral("Imported"));
            const QString renamed = idOf(QStringLiteral("Portable (imported)"));
            if (renamed.isEmpty() || fileValue(local, QStringLiteral("limiter.ceiling_db")).toDouble() != -3.0)
                d.fail(QStringLiteral("name conflict: 'Portable (imported)' missing or local changed"));
            else
                d.log(QStringLiteral("name conflict: imported as 'Portable (imported)', local kept"));
        }
    }

    // 19. Back up the library (slowed: the progress strip is seen).
    const QString backup = work + QStringLiteral("/library.ciayn-backup");
    {
        presets.faults().fsync_delay_ms = 150;
        bool stripSeen = false;
        if (ui.chooseFile(QStringLiteral("presetBackup"), QStringLiteral("presetBackupFile"), backup)) {
            QObject* strip = obj(QStringLiteral("presetJobStrip"));
            waitUntil([&] {
                stripSeen = stripSeen || (strip != nullptr && strip->property("visible").toBool());
                return !presets.busy() && !ui.resultText().isEmpty();
            }, 30000);
        }
        presets.faults() = {};
        if (!ui.jobDone(QStringLiteral("Backed up")) || !QFileInfo::exists(backup) || !stripSeen)
            d.fail(QStringLiteral("backup: strip seen %1, file %2").arg(stripSeen).arg(QFileInfo::exists(backup)));
        else
            d.log(QStringLiteral("backup: %1 (progress strip shown)").arg(ui.resultText()));
    }
    const int librarySize = static_cast<int>(presets.presets().size());

    // 20. Merge restore after a deletion: the preset comes back.
    const QString victim = idOf(QStringLiteral("Portable (imported)"));
    presets.removePreset(victim, 0, QString());
    if (ui.previewRestore(backup)) {
        if (!ui.restorePlan().value(QStringLiteral("verified")).toBool()
            || !obj(QStringLiteral("presetRestoreOk"))->property("enabled").toBool())
            d.fail(QStringLiteral("merge restore: not verified / Restore disabled"));
        press(QStringLiteral("presetRestoreOk"));
        if (ui.jobDone(QStringLiteral("Restored")) && presets.exists(victim))
            d.log(QStringLiteral("merge restore: %1").arg(ui.resultText()));
        else
            d.fail(QStringLiteral("merge restore did not bring back the deleted preset"));
    } else {
        d.fail(QStringLiteral("restore preview did not open"));
    }

    // 21. Replace restore: an extra preset is removed. Needs the checkbox;
    //     Cancel first changes nothing.
    const QString extra = presets.duplicatePreset(QStringLiteral("neutral"), QStringLiteral("Extra")).value(QStringLiteral("id")).toString();
    if (ui.previewRestore(backup) && ui.chooseReplace()) {
        if (ui.restorePlan().value(QStringLiteral("counts")).toMap().value(QStringLiteral("remove")).toInt() != 1)
            d.fail(QStringLiteral("replace preview: 'Extra' not listed for removal"));
        if (obj(QStringLiteral("presetRestoreOk"))->property("enabled").toBool()
            || !obj(QStringLiteral("presetRestoreConfirm"))->property("visible").toBool())
            d.fail(QStringLiteral("replace: Restore enabled without the confirmation"));
        press(QStringLiteral("presetRestoreCancel"));
        closed(QStringLiteral("presetRestoreDialog"));
        pump(300);
        if (!presets.exists(extra))
            d.fail(QStringLiteral("cancelled replace removed a preset"));
    }
    if (ui.previewRestore(backup) && ui.chooseReplace()) {
        find(root, QStringLiteral("presetRestoreDialog"))->setProperty("confirmed", true);
        pump(50);
        press(QStringLiteral("presetRestoreOk"));
        ui.jobDone(QStringLiteral("Restored"));
        const QVariantMap r = presets.lastResult();
        const QString snap = r.value(QStringLiteral("snapshot")).toString();
        if (presets.exists(extra) || !r.value(QStringLiteral("exact")).toBool() || !ui.resultText().contains(QStringLiteral("exactly"))
            || snap.isEmpty() || !QFileInfo::exists(snap) || static_cast<int>(presets.presets().size()) != librarySize)
            d.fail(QStringLiteral("replace restore: extra kept %1, exact %2, snapshot '%3', rows %4/%5")
                       .arg(presets.exists(extra)).arg(r.value(QStringLiteral("exact")).toBool()).arg(snap)
                       .arg(presets.presets().size()).arg(librarySize));
        else
            d.log(QStringLiteral("replace restore: %1").arg(ui.resultText()));
    }

    // 22. A corrupted backup: the exact failure, Restore disabled.
    {
        const QString bad = work + QStringLiteral("/bad.ciayn-backup");
        QFile::remove(bad);
        QFile::copy(backup, bad);
        QFile f(bad);
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        if (f.open(QIODevice::ReadWrite)) {
            f.seek(f.size() / 2);
            f.write("!");
            f.close();
        }
        if (ui.chooseFile(QStringLiteral("presetRestore"), QStringLiteral("presetRestoreFile"), bad)
            && opened(QStringLiteral("presetRestoreDialog"))) {
            waitUntil([&] { return !presets.busy() && ui.restorePlan().contains(QStringLiteral("code")); }, 10000);
            const QString text = obj(QStringLiteral("presetRestoreIntegrity"))->property("text").toString();
            if (obj(QStringLiteral("presetRestoreOk"))->property("enabled").toBool() || !text.contains(QStringLiteral("cannot be used")))
                d.fail(QStringLiteral("corrupted backup: '%1'").arg(text));
            else
                d.log(QStringLiteral("corrupted backup refused: %1").arg(text));
            press(QStringLiteral("presetRestoreCancel"));
            closed(QStringLiteral("presetRestoreDialog"));
        }
    }

    // 23. A backup with an excluded (unsafe) file: the restore says
    //     "with omissions" and lists it.
    {
        const QString link = presets.directory() + QStringLiteral("/") + QString(32, QLatin1Char('e')) + QStringLiteral(".json");
        QFile::link(exported, link);
        const QString withLink = work + QStringLiteral("/excluded.ciayn-backup");
        if (ui.chooseFile(QStringLiteral("presetBackup"), QStringLiteral("presetBackupFile"), withLink))
            ui.jobDone(QStringLiteral("left out"));
        QFile::remove(link);
        if (ui.chooseFile(QStringLiteral("presetRestore"), QStringLiteral("presetRestoreFile"), withLink)
            && opened(QStringLiteral("presetRestoreDialog"))
            && waitUntil([&] { return !presets.busy() && ui.restorePlan().value(QStringLiteral("verified")).toBool(); }, 10000)
            && ui.chooseReplace()) {
            const QString om = obj(QStringLiteral("presetRestoreOmissions"))->property("text").toString();
            if (!om.contains(QStringLiteral("not be exact")))
                d.fail(QStringLiteral("omissions not previewed: '%1'").arg(om));
            find(root, QStringLiteral("presetRestoreDialog"))->setProperty("confirmed", true);
            pump(50);
            press(QStringLiteral("presetRestoreOk"));
            ui.jobDone(QStringLiteral("omissions"));
            const QString details = obj(QStringLiteral("presetTransferDetails"))->property("text").toString();
            if (presets.lastResult().value(QStringLiteral("exact")).toBool() || !details.contains(QString(32, QLatin1Char('e'))))
                d.fail(QStringLiteral("excluded file: exact %1, details '%2'")
                           .arg(presets.lastResult().value(QStringLiteral("exact")).toBool()).arg(details));
            else
                d.log(QStringLiteral("restore with omissions: %1 | %2").arg(ui.resultText(), details));
        } else {
            d.fail(QStringLiteral("restore of the backup with an excluded file did not preview"));
        }
    }

    // 24. The active preset replaced outside the GUI (the store, as the CLI
    //     would): the engine itself detaches it as "replaced".
    {
        const QString pid = idOf(QStringLiteral("Portable"));
        press(QStringLiteral("presetLoad_") + pid);
        if (opened(QStringLiteral("presetDiscardDialog")))
            press(QStringLiteral("presetDiscardOk"));
        if (opened(QStringLiteral("reconfigureDialog")))
            press(QStringLiteral("reconfigureApply"));
        if (!waitUntil([&] { return engine.presetId() == pid && engine.settled() && !engine.presetModified(); }, 10000)) {
            d.fail(QStringLiteral("Portable not loaded (%1)").arg(engine.presetText()));
        } else {
            const QVariantMap before = engineValues();
            QVariantMap v = presets.read(pid).value(QStringLiteral("parameters")).toMap();
            v.insert(QStringLiteral("limiter.ceiling_db"), -9.0);
            presets.updatePreset(pid, presets.preset(pid).value(QStringLiteral("revision")).toInt(), v);
            if (!waitUntil([&] {
                    return engine.presetSource() == QStringLiteral("unsaved")
                           && engine.detachedFrom().value(QStringLiteral("reason")).toString() == QStringLiteral("replaced");
                }, 5000)
                || !engine.presetText().contains(QStringLiteral("replaced")) || engineValues() != before)
                d.fail(QStringLiteral("replaced elsewhere: %1").arg(engine.presetText()));
            else
                d.log(QStringLiteral("replaced elsewhere: '%1', sound unchanged").arg(engine.presetText()));
        }
    }
    return finish(d, warnings);
}

int runLiveTransferSelfTest(QObject* root, CiaynController& controller, EngineControl& engine, PresetManager& presets,
                            const QStringList& warnings)
{
    Driver d(root, controller, engine, "live-transfer");
    PresetUi ui(d, root, presets);
    const int holdMs = qEnvironmentVariableIsEmpty("CIAYN_LIVE_HOLD_MS") ? 4000
                                                                         : qEnvironmentVariableIntValue("CIAYN_LIVE_HOLD_MS");
    const QString work = qEnvironmentVariable("CIAYN_LIVE_TRANSFER_DIR");
    if (work.isEmpty() || !QDir::isAbsolutePath(work)) {
        d.fail(QStringLiteral("CIAYN_LIVE_TRANSFER_DIR (absolute) is required"));
        return finish(d, warnings);
    }
    if (!waitUntil([&] { return engine.connected() && engine.sampleRate() > 0 && engine.settled(); }, 20000)) {
        d.fail(QStringLiteral("not connected to the engine: %1").arg(engine.connectionText()));
        return finish(d, warnings);
    }
    const QString p1 = ui.idOf(QStringLiteral("P1 transfer"));
    if (p1.isEmpty() || !waitUntil([&] { return engine.presetId() == p1; }, 5000)) {
        d.fail(QStringLiteral("the engine does not run P1 from startup (%1)").arg(engine.presetText()));
        return finish(d, warnings);
    }
    const auto state = [&](const QString& name, const QString& extra = {}) {
        d.log(QStringLiteral("state %1 instance=%2 preset=\"%3\" source=%4 latency=%5%6")
                  .arg(name, engine.instanceId(), engine.presetText(), engine.presetSource())
                  .arg(engine.latencySamples())
                  .arg(extra.isEmpty() ? QString() : QStringLiteral(" ") + extra));
        pump(holdMs);
    };
    const auto loadP1 = [&] {
        if (!ui.press(QStringLiteral("presetLoad_") + p1))
            return false;
        d.confirmDiscard();
        return waitUntil([&] { return engine.presetId() == p1 && engine.settled() && !engine.presetModified(); }, 15000);
    };
    state(QStringLiteral("ready"));

    // 1. Export P1, delete it (active and startup; replacement Neutral),
    //    import it through the preview, set it as startup, load it live.
    const QString exported = work + QStringLiteral("/P1.ciayn-preset.json");
    if (!ui.chooseFile(QStringLiteral("presetExport_") + p1, QStringLiteral("presetExportFile"), exported)
        || !ui.jobDone(QStringLiteral("Exported")))
        return finish(d, warnings);
    if (ui.press(QStringLiteral("presetDelete_") + p1) && ui.opened(QStringLiteral("presetDeleteDialog"))) {
        find(root, QStringLiteral("presetReplacement"))->setProperty("currentIndex", 0);   // Neutral
        ui.press(QStringLiteral("presetDeleteOk"));
    }
    if (!waitUntil([&] { return !presets.exists(p1) && engine.presetSource() == QStringLiteral("unsaved"); }, 5000)) {
        d.fail(QStringLiteral("delete of P1: %1").arg(engine.presetText()));
        return finish(d, warnings);
    }
    state(QStringLiteral("deleted"));
    if (ui.chooseFile(QStringLiteral("presetImport"), QStringLiteral("presetImportFile"), exported)
        && ui.opened(QStringLiteral("presetImportDialog"))
        && waitUntil([&] { return !presets.busy() && ui.importPlan().value(QStringLiteral("status")).toString() == QStringLiteral("ready"); }, 5000)) {
        ui.press(QStringLiteral("presetImportOk"));
        ui.jobDone(QStringLiteral("Imported"));
    }
    if (!presets.exists(p1)) {
        d.fail(QStringLiteral("import did not recreate P1 with its id"));
        return finish(d, warnings);
    }
    ui.press(QStringLiteral("presetStartup_") + p1);
    if (presets.startup() != QStringLiteral("custom:") + p1)
        d.fail(QStringLiteral("Set as startup: %1").arg(presets.startup()));
    if (!loadP1()) {
        d.fail(QStringLiteral("imported P1 not loaded (%1)").arg(engine.presetText()));
        return finish(d, warnings);
    }
    state(QStringLiteral("imported"));

    // 2. Back up; replace-restore an empty backup, then the full one.
    const QString backup = work + QStringLiteral("/library.ciayn-backup");
    if (!ui.chooseFile(QStringLiteral("presetBackup"), QStringLiteral("presetBackupFile"), backup)
        || !ui.jobDone(QStringLiteral("Backed up")))
        return finish(d, warnings);
    if (ui.previewRestore(work + QStringLiteral("/empty.ciayn-backup")) && ui.chooseReplace()) {
        ui.confirmRestore();
        ui.jobDone(QStringLiteral("Restored"));
    }
    if (presets.exists(p1)
        || !waitUntil([&] { return engine.presetSource() == QStringLiteral("unsaved"); }, 5000)) {
        d.fail(QStringLiteral("empty restore: P1 kept %1, engine %2").arg(presets.exists(p1)).arg(engine.presetText()));
        return finish(d, warnings);
    }
    state(QStringLiteral("emptied"), QStringLiteral("reason=%1").arg(engine.detachedFrom().value(QStringLiteral("reason")).toString()));
    if (ui.previewRestore(backup) && ui.chooseReplace()) {
        ui.confirmRestore();
        ui.jobDone(QStringLiteral("Restored"));
    }
    const bool exact = presets.lastResult().value(QStringLiteral("exact")).toBool();
    if (!presets.exists(p1) || presets.startup() != QStringLiteral("custom:") + p1 || !exact
        || !ui.resultText().contains(QStringLiteral("exactly"))) {
        d.fail(QStringLiteral("full restore: P1 %1, startup %2, exact %3, '%4'")
                   .arg(presets.exists(p1)).arg(presets.startup()).arg(exact).arg(ui.resultText()));
        return finish(d, warnings);
    }
    d.log(QStringLiteral("restore: %1").arg(ui.resultText()));
    if (!loadP1()) {
        d.fail(QStringLiteral("restored P1 not loaded (%1)").arg(engine.presetText()));
        return finish(d, warnings);
    }
    state(QStringLiteral("restored"), QStringLiteral("exact=1 startup=%1").arg(presets.startup()));

    // 3. The script updates P1 with ciayn-presets (not the GUI): the engine
    //    detaches it as replaced by itself.
    d.log(QStringLiteral("state await-update id=%1").arg(p1));
    if (!waitUntil([&] {
            return engine.presetSource() == QStringLiteral("unsaved")
                   && engine.detachedFrom().value(QStringLiteral("reason")).toString() == QStringLiteral("replaced");
        }, 30000)) {
        d.fail(QStringLiteral("CLI update not detected: %1").arg(engine.presetText()));
        return finish(d, warnings);
    }
    QObject* active = find(root, QStringLiteral("presetActiveText"));
    const QString shown = active != nullptr ? active->property("text").toString() : QString();
    if (!shown.contains(QStringLiteral("replaced")))
        d.fail(QStringLiteral("the GUI does not show the replacement: '%1'").arg(shown));
    state(QStringLiteral("replaced"), QStringLiteral("shown=\"%1\"").arg(shown));

    // 4. Load the (updated) P1 again.
    if (!loadP1()) {
        d.fail(QStringLiteral("updated P1 not loaded (%1)").arg(engine.presetText()));
        return finish(d, warnings);
    }
    state(QStringLiteral("updated"));
    d.log(QStringLiteral("done"));
    return finish(d, warnings);
}

} // namespace ciayn::gui
