// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// GUI preferences stored with QSettings (Milestone 14): window geometry,
// current page, display preferences and theme accent. Nothing system-related
// and no secrets are stored. Exposed to QML as the AppSettings singleton.

#include <QObject>
#include <QRect>
#include <QSettings>
#include <QString>
#include <QtQml/qqmlregistration.h>

#include <memory>

class QQmlEngine;
class QJSEngine;

namespace ciayn::gui {

class AppSettings final : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(int currentPage READ currentPage WRITE setCurrentPage NOTIFY currentPageChanged)
    Q_PROPERTY(QString latencyUnit READ latencyUnit WRITE setLatencyUnit NOTIFY latencyUnitChanged)
    Q_PROPERTY(QString accent READ accent WRITE setAccent NOTIFY accentChanged)
    Q_PROPERTY(bool compact READ compact WRITE setCompact NOTIFY compactChanged)
    Q_PROPERTY(QString preferredPreset READ preferredPreset WRITE setPreferredPreset NOTIFY preferredPresetChanged)
    Q_PROPERTY(QRect windowGeometry READ windowGeometry WRITE setWindowGeometry NOTIFY windowGeometryChanged)
    Q_PROPERTY(bool windowMaximized READ windowMaximized WRITE setWindowMaximized NOTIFY windowMaximizedChanged)
    Q_PROPERTY(bool routingIntroAccepted READ routingIntroAccepted WRITE setRoutingIntroAccepted
                   NOTIFY routingIntroAcceptedChanged)

public:
    // The platform's user settings (~/.config/CiAYN/CiAYN Audio.conf).
    // Deliberately NOT default-constructible: Qt's QML_SINGLETON prefers a
    // default constructor over create(), which would give QML a second
    // instance that ignores the file chosen in main() (see the static_assert
    // in app_settings.cpp).
    explicit AppSettings(QObject* parent);
    // Explicit INI file (tests).
    explicit AppSettings(const QString& iniPath, QObject* parent = nullptr);

    static AppSettings* create(QQmlEngine*, QJSEngine*);
    static void setInstance(AppSettings* instance);

    int currentPage() const;
    void setCurrentPage(int page);
    QString latencyUnit() const;   // "ms" or "samples"
    void setLatencyUnit(const QString& unit);
    QString accent() const;        // "teal", "amber" or "violet"
    void setAccent(const QString& accent);
    bool compact() const;
    void setCompact(bool compact);
    QString preferredPreset() const;   // preset used by the next "Enable"
    void setPreferredPreset(const QString& preset);
    // M17: the stored preference ("" if none), removed from the settings
    // (it is migrated once into the preset store's startup selection).
    QString takeStoredPreferredPreset();
    QRect windowGeometry() const;   // invalid rect = no saved geometry
    void setWindowGeometry(const QRect& rect);
    bool windowMaximized() const;
    void setWindowMaximized(bool maximized);
    // M19: the user confirmed what turning routing on does (applications
    // muted briefly, the session manager restarts); asked once.
    bool routingIntroAccepted() const;
    void setRoutingIntroAccepted(bool accepted);

    Q_INVOKABLE void sync();
    QString fileName() const;

signals:
    void currentPageChanged();
    void latencyUnitChanged();
    void accentChanged();
    void compactChanged();
    void preferredPresetChanged();
    void windowGeometryChanged();
    void windowMaximizedChanged();
    void routingIntroAcceptedChanged();

private:
    std::unique_ptr<QSettings> settings_;
};

} // namespace ciayn::gui
