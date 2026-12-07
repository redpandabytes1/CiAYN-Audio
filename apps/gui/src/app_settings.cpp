// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_settings.h"

#include <QJSEngine>
#include <QQmlEngine>

#include <type_traits>

namespace ciayn::gui {

// QML must use the instance registered with setInstance() through create().
static_assert(!std::is_default_constructible_v<AppSettings>,
              "a default-constructible QML_SINGLETON bypasses AppSettings::create()");

namespace {
AppSettings* g_instance = nullptr;

const QString kPage = QStringLiteral("ui/currentPage");
const QString kLatencyUnit = QStringLiteral("ui/latencyUnit");
const QString kAccent = QStringLiteral("ui/accent");
const QString kCompact = QStringLiteral("ui/compact");
const QString kRoutingIntro = QStringLiteral("routing/introAccepted");
const QString kPreset = QStringLiteral("routing/preferredPreset");
const QString kGeometry = QStringLiteral("window/geometry");
const QString kMaximized = QStringLiteral("window/maximized");
} // namespace

AppSettings::AppSettings(QObject* parent)
    : QObject(parent)
    , settings_(std::make_unique<QSettings>(QStringLiteral("CiAYN"), QStringLiteral("CiAYN Audio")))
{
}

AppSettings::AppSettings(const QString& iniPath, QObject* parent)
    : QObject(parent)
    , settings_(std::make_unique<QSettings>(iniPath, QSettings::IniFormat))
{
}

AppSettings* AppSettings::create(QQmlEngine*, QJSEngine*)
{
    Q_ASSERT(g_instance != nullptr);
    QJSEngine::setObjectOwnership(g_instance, QJSEngine::CppOwnership);
    return g_instance;
}

void AppSettings::setInstance(AppSettings* instance) { g_instance = instance; }

int AppSettings::currentPage() const { return settings_->value(kPage, 0).toInt(); }

void AppSettings::setCurrentPage(int page)
{
    if (page == currentPage())
        return;
    settings_->setValue(kPage, page);
    emit currentPageChanged();
}

QString AppSettings::latencyUnit() const
{
    const QString u = settings_->value(kLatencyUnit, QStringLiteral("ms")).toString();
    return u == QStringLiteral("samples") ? u : QStringLiteral("ms");
}

void AppSettings::setLatencyUnit(const QString& unit)
{
    if (unit != QStringLiteral("ms") && unit != QStringLiteral("samples"))
        return;
    if (unit == latencyUnit())
        return;
    settings_->setValue(kLatencyUnit, unit);
    emit latencyUnitChanged();
}

QString AppSettings::accent() const
{
    const QString a = settings_->value(kAccent, QStringLiteral("teal")).toString();
    return (a == QStringLiteral("amber") || a == QStringLiteral("violet")) ? a : QStringLiteral("teal");
}

void AppSettings::setAccent(const QString& accent)
{
    if (accent != QStringLiteral("teal") && accent != QStringLiteral("amber")
        && accent != QStringLiteral("violet"))
        return;
    if (accent == this->accent())
        return;
    settings_->setValue(kAccent, accent);
    emit accentChanged();
}

bool AppSettings::compact() const { return settings_->value(kCompact, false).toBool(); }

bool AppSettings::routingIntroAccepted() const { return settings_->value(kRoutingIntro, false).toBool(); }

void AppSettings::setRoutingIntroAccepted(bool accepted)
{
    if (accepted == routingIntroAccepted())
        return;
    settings_->setValue(kRoutingIntro, accepted);
    emit routingIntroAcceptedChanged();
}

void AppSettings::setCompact(bool compact)
{
    if (compact == this->compact())
        return;
    settings_->setValue(kCompact, compact);
    emit compactChanged();
}

QString AppSettings::preferredPreset() const
{
    const QString p = settings_->value(kPreset, QStringLiteral("neutral")).toString();
    return p == QStringLiteral("demo") ? p : QStringLiteral("neutral");
}

QString AppSettings::takeStoredPreferredPreset()
{
    if (!settings_->contains(kPreset))
        return {};
    const QString p = preferredPreset();
    settings_->remove(kPreset);
    emit preferredPresetChanged();
    return p;
}

void AppSettings::setPreferredPreset(const QString& preset)
{
    if (preset != QStringLiteral("neutral") && preset != QStringLiteral("demo"))
        return;
    if (preset == preferredPreset())
        return;
    settings_->setValue(kPreset, preset);
    emit preferredPresetChanged();
}

QRect AppSettings::windowGeometry() const { return settings_->value(kGeometry).toRect(); }

void AppSettings::setWindowGeometry(const QRect& rect)
{
    if (!rect.isValid() || rect == windowGeometry())
        return;
    settings_->setValue(kGeometry, rect);
    emit windowGeometryChanged();
}

bool AppSettings::windowMaximized() const { return settings_->value(kMaximized, false).toBool(); }

void AppSettings::setWindowMaximized(bool maximized)
{
    if (maximized == windowMaximized())
        return;
    settings_->setValue(kMaximized, maximized);
    emit windowMaximizedChanged();
}

void AppSettings::sync() { settings_->sync(); }

QString AppSettings::fileName() const { return settings_->fileName(); }

} // namespace ciayn::gui
