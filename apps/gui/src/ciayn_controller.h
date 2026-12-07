// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// CiaynController - application state and commands for the QML GUI
// (Milestone 14). Exposed to QML as the CiaynController singleton.
//
// The controller never touches DSP objects. All audio control goes through
// the existing routing helper `tools/ciayn-routing`, run asynchronously:
//   status --json            polled every pollIntervalMs (never overlapping)
//   enable --preset P        start temporary routing
//   disable                  stop routing
//   bypass on|off            WirePlumber routing bypass
//   restart --preset P       apply another preset (presets are start-up config)
//   preset-info --preset P   the preset's actual effect values (offline chain)
// The GUI never enables routing by itself, never changes the default output,
// and closing it leaves routing as it is.

#include "helper_process.h"
#include "status_parser.h"

#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <functional>

class QQmlEngine;
class QJSEngine;

namespace ciayn::gui {

class AppSettings;

class CiaynController final : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QString version READ version CONSTANT)
    Q_PROPERTY(QString helperPath READ helperPath CONSTANT)

    Q_PROPERTY(bool hasStatus READ hasStatus NOTIFY statusChanged)
    Q_PROPERTY(bool helperAvailable READ helperAvailable NOTIFY statusChanged)
    Q_PROPERTY(PipeWireState pipewireState READ pipewireState NOTIFY statusChanged)
    Q_PROPERTY(QString pipewireError READ pipewireError NOTIFY statusChanged)
    Q_PROPERTY(RoutingState routingState READ routingState NOTIFY statusChanged)
    Q_PROPERTY(QString routingStateText READ routingStateText NOTIFY statusChanged)
    Q_PROPERTY(bool routingRunning READ routingRunning NOTIFY statusChanged)
    // M19: routing is turned on (also while failed / muted): Stop applies.
    Q_PROPERTY(bool routingEnabled READ routingEnabled NOTIFY statusChanged)
    // Routing is off and can be turned on.
    Q_PROPERTY(bool canStart READ canStart NOTIFY statusChanged)
    // failed / guard-lost: Retry applies.
    Q_PROPERTY(bool canRetry READ canRetry NOTIFY statusChanged)
    // Every state but off and bypassed keeps applications silent.
    Q_PROPERTY(bool muted READ muted NOTIFY statusChanged)
    Q_PROPERTY(QString failureText READ failureText NOTIFY statusChanged)
    Q_PROPERTY(QStringList heldStreams READ heldStreams NOTIFY statusChanged)
    Q_PROPERTY(bool guardInstalled READ guardInstalled NOTIFY statusChanged)
    Q_PROPERTY(bool bypassed READ bypassed NOTIFY statusChanged)
    Q_PROPERTY(bool healthy READ healthy NOTIFY statusChanged)
    Q_PROPERTY(QStringList issues READ issues NOTIFY statusChanged)
    Q_PROPERTY(QStringList recovery READ recovery NOTIFY statusChanged)
    Q_PROPERTY(QStringList streams READ streams NOTIFY statusChanged)
    // Node names CiAYN's output is linked to (normally the default output).
    Q_PROPERTY(QStringList routingOutputs READ routingOutputs NOTIFY statusChanged)
    Q_PROPERTY(QVariantMap currentOutput READ currentOutput NOTIFY statusChanged)
    Q_PROPERTY(QVariantList outputs READ outputs NOTIFY statusChanged)
    Q_PROPERTY(int sampleRate READ sampleRate NOTIFY statusChanged)
    Q_PROPERTY(QString sampleRateSource READ sampleRateSource NOTIFY statusChanged)
    Q_PROPERTY(int graphQuantum READ graphQuantum NOTIFY statusChanged)
    Q_PROPERTY(int latencySamples READ latencySamples NOTIFY statusChanged)
    Q_PROPERTY(double latencyMs READ latencyMs NOTIFY statusChanged)
    Q_PROPERTY(QString runningPreset READ runningPreset NOTIFY statusChanged)
    Q_PROPERTY(QString controlSocket READ controlSocket NOTIFY statusChanged)
    Q_PROPERTY(QString lastUpdated READ lastUpdated NOTIFY statusChanged)

    Q_PROPERTY(QString selectedPreset READ selectedPreset NOTIFY presetChanged)
    Q_PROPERTY(QString pendingPreset READ pendingPreset NOTIFY presetChanged)
    Q_PROPERTY(QString displayedPreset READ displayedPreset NOTIFY presetChanged)

    Q_PROPERTY(QVariantMap presetInfo READ presetInfo NOTIFY presetInfoChanged)
    Q_PROPERTY(QString presetInfoError READ presetInfoError NOTIFY presetInfoChanged)
    // True while presetInfo describes the running engine's values in effect
    // (M16, ciayn-preset-info --values), false for a preset's own values.
    Q_PROPERTY(bool presetInfoLive READ presetInfoLive NOTIFY presetInfoChanged)

    Q_PROPERTY(bool busy READ busy NOTIFY operationChanged)
    Q_PROPERTY(QString operation READ operation NOTIFY operationChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY operationChanged)
    Q_PROPERTY(QString lastMessage READ lastMessage NOTIFY operationChanged)
    Q_PROPERTY(QVariantList activity READ activity NOTIFY operationChanged)

public:
    enum PipeWireState { PipeWireUnknown, PipeWireConnected, PipeWireUnavailable };
    Q_ENUM(PipeWireState)

    enum RoutingState {
        RoutingUnknown,
        RoutingOff,
        RoutingActive,
        RoutingBypassed,
        RoutingStarting,
        RoutingStopping,
        RoutingRestarting,
        RoutingError,
        // M19 (fail-closed routing, from the helper's "safety"):
        RoutingSecuring,       // arming: gate and guard being set up (muted)
        RoutingReadyIdle,      // on and ready, no audio playing
        RoutingFailed,         // failed: applications muted; Retry / Turn off
        RoutingGuardLost,      // the guard is no longer effective: muted; Retry
        RoutingGuardMissing,   // off, and the gate guard is not installed
    };
    Q_ENUM(RoutingState)

    struct Config {
        QString helperPath;        // tools/ciayn-routing
        QString audioBinaryPath;   // ciayn-audio (passed as --binary); may be empty
        int pollIntervalMs{1500};
        int statusTimeoutMs{8000};
        // enable / retry restart WirePlumber and wait for the engine (systemd
    // start timeout 30 s), so commands get more time than in M14.
    int commandTimeoutMs{90000};
        bool autoPoll{true};
        // Testing only: global helper options for a private test stack
        // (--test-units ciayn-test-… --test-runtime DIR …), put before every
        // command.
        QStringList helperTestArgs;
        // User preset directory passed to enable/restart (--preset-dir, M17);
        // empty: the helper's default.
        QString presetDir;
    };

    explicit CiaynController(Config config, AppSettings* settings = nullptr,
                             QObject* parent = nullptr);
    ~CiaynController() override;

    static CiaynController* create(QQmlEngine*, QJSEngine*);
    static void setInstance(CiaynController* instance);

    QString version() const;
    QString helperPath() const { return config_.helperPath; }

    bool hasStatus() const noexcept { return hasStatus_; }
    bool helperAvailable() const noexcept { return helperAvailable_; }
    PipeWireState pipewireState() const noexcept { return pipewireState_; }
    QString pipewireError() const { return status_.pipewireError; }
    RoutingState routingState() const noexcept;
    QString routingStateText() const;
    bool routingRunning() const noexcept { return status_.valid && status_.running; }
    bool bypassed() const noexcept { return status_.valid && status_.bypassed; }
    bool healthy() const noexcept { return !status_.valid || status_.healthy; }
    bool routingEnabled() const noexcept;
    bool canStart() const noexcept;
    bool canRetry() const noexcept;
    bool muted() const noexcept;
    QString failureText() const;
    QStringList heldStreams() const { return status_.valid ? status_.heldStreams : QStringList{}; }
    bool guardInstalled() const noexcept { return status_.valid && status_.guardInstalled; }
    QStringList issues() const { return status_.issues; }
    QStringList recovery() const { return status_.recovery; }
    QStringList streams() const { return status_.streamsIntoCiayn; }
    QStringList routingOutputs() const { return status_.running ? status_.outputTo : QStringList{}; }
    QVariantMap currentOutput() const;
    QVariantList outputs() const;
    int sampleRate() const noexcept { return status_.sampleRate; }
    QString sampleRateSource() const { return status_.sampleRateSource; }
    int graphQuantum() const noexcept { return status_.graphQuantum; }
    int latencySamples() const noexcept { return status_.latencySamples; }
    double latencyMs() const noexcept;
    // The engine's live preset when runtime control reports it (it changes
    // with load_preset), otherwise the preset routing was started with.
    QString runningPreset() const
    {
        return routingRunning() && !runningPresetOverride_.isEmpty() ? runningPresetOverride_
                                                                       : status_.runningPreset;
    }
    QString controlSocket() const { return status_.controlSocket; }
    bool presetInfoLive() const noexcept { return presetInfoLive_; }

    // M16, called by EngineControl. setLiveState: the connected engine's
    // preset and its values in effect (compact JSON object of parameter id
    // -> value); presetInfo then describes them (ciayn-preset-info
    // --values). Empty preset: not connected (the M14 behaviour).
    void setLiveState(const QString& preset, const QString& valuesJson);
    // A live preset load succeeded: it becomes the preferred preset too.
    void noteLivePreset(const QString& preset);
    // When set and it returns true, requestPreset() hands a preset change
    // of the running engine to it (a live load_preset) instead of
    // restarting routing.
    void setLivePresetHandler(std::function<bool(const QString&)> handler)
    {
        livePresetHandler_ = std::move(handler);
    }
    // User presets (M17). When set, the selection for the next start is the
    // preset store's startup selection: requestPreset() with routing off
    // writes it through `handler` (false: refused), Enable passes no preset
    // (the helper's default reads it), and setStartupSelection() mirrors it.
    void setStartupHandler(std::function<bool(const QString&)> handler)
    {
        startupHandler_ = std::move(handler);
    }
    void setStartupSelection(const QString& selection);
    // The saved values (compact JSON) of "custom:<id>", for preset-info.
    void setCustomValuesProvider(std::function<QString(const QString&)> provider)
    {
        customValues_ = std::move(provider);
    }
    QString lastUpdated() const { return lastUpdated_; }

    QString selectedPreset() const { return selectedPreset_; }
    QString pendingPreset() const { return pendingPreset_; }
    QString displayedPreset() const;

    QVariantMap presetInfo() const { return presetInfo_; }
    QString presetInfoError() const { return presetInfoError_; }

    bool busy() const noexcept { return commandProc_.isRunning(); }
    QString operation() const { return operation_; }
    QString lastError() const { return lastError_; }
    QString lastMessage() const { return lastMessage_; }
    QVariantList activity() const { return activity_; }

    // Command lines (without the program) - exposed for tests.
    QStringList statusArguments() const;
    QStringList enableArguments(const QString& preset) const;
    QStringList disableArguments() const;
    QStringList bypassArguments(bool on) const;
    QStringList restartArguments(const QString& preset) const;
    QStringList presetInfoArguments(const QString& preset, int rate) const;
    QStringList retryArguments() const;
    QStringList guardInstallArguments() const;

    // Test access.
    const HelperProcess& statusProcess() const { return statusProc_; }
    const HelperProcess& commandProcess() const { return commandProc_; }

public slots:
    void refresh();
    // Turn routing on. Before the first start the user confirms what it does
    // (startConfirmationRequested -> confirmStart); without the gate guard
    // the user is asked to install it (guardInstallRequested ->
    // installGuard). Neither happens silently.
    void enableRouting();
    void confirmStart();
    void installGuard();
    void retry();
    void disableRouting();
    void setBypass(bool on);
    // Selects a preset. While routing runs, a different preset needs a
    // restart: presetConfirmationRequested() is emitted and nothing happens
    // until confirmPresetChange().
    void requestPreset(const QString& preset);
    void confirmPresetChange();
    void cancelPresetChange();
    void clearError();

signals:
    void statusChanged();
    void presetChanged();
    void presetInfoChanged();
    void operationChanged();
    void presetConfirmationRequested(const QString& preset);
    void startConfirmationRequested();
    void guardInstallRequested();
    void commandFinished(const QString& command, bool ok);
    void statusReceived();

private:
    QStringList baseArguments() const;
    bool checkHelper();
    bool startCommand(const QString& command, const QStringList& args, RoutingState transitional,
                      const QString& description);
    void onStatusFinished(const HelperResult& result);
    void onCommandFinished(const HelperResult& result);
    void onPresetInfoFinished(const HelperResult& result);
    void requestPresetInfo();
    void setError(const QString& error);
    void addActivity(const QString& text, bool error);
    QString presetInfoPreset() const;

    Config config_;
    AppSettings* settings_{nullptr};
    HelperProcess statusProc_;
    HelperProcess commandProc_;
    HelperProcess infoProc_;
    QTimer poll_;

    RoutingStatus status_;
    bool hasStatus_{false};
    bool helperAvailable_{false};
    bool refreshQueued_{false};
    PipeWireState pipewireState_{PipeWireUnknown};
    RoutingState transitional_{RoutingUnknown};
    bool statusError_{false};
    QString lastUpdated_;

    QString selectedPreset_{QStringLiteral("neutral")};
    QString pendingPreset_;
    QString commandName_;
    QString commandPreset_;
    bool startAfterGuard_{false};

    QVariantMap presetInfo_;
    QString presetInfoError_;
    QString presetInfoKey_;      // "preset@rate" loaded or loading
    bool presetInfoQueued_{false};
    bool presetInfoLive_{false};
    bool presetInfoRequestLive_{false};
    QString liveInfoPreset_;     // M16: the engine's preset and values in
    QString liveInfoValues_;     // effect (compact JSON), from EngineControl
    QString runningPresetOverride_;   // the engine's live preset (load_preset)
    std::function<bool(const QString&)> livePresetHandler_;
    std::function<bool(const QString&)> startupHandler_;
    std::function<QString(const QString&)> customValues_;

    QString operation_;
    QString lastError_;
    QString lastMessage_;
    QVariantList activity_;
};

} // namespace ciayn::gui
