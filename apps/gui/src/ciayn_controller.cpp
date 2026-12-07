// SPDX-License-Identifier: GPL-3.0-or-later
#include "ciayn_controller.h"

#include "app_settings.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJSEngine>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQmlEngine>

#ifndef CIAYN_VERSION
#define CIAYN_VERSION "0.0.0"
#endif

namespace ciayn::gui {

namespace {

CiaynController* g_instance = nullptr;

constexpr int kStatusExitHealthy = 0;
constexpr int kStatusExitIssues = 1;      // valid JSON, graph problems listed
constexpr int kStatusExitNoPipeWire = 3;  // valid JSON, PipeWire unavailable
constexpr int kMaxActivity = 8;

bool factoryPreset(const QString& p)
{
    return p == QStringLiteral("neutral") || p == QStringLiteral("demo");
}

// neutral, demo or custom:<32 lowercase hex> (M17).
bool validPreset(const QString& p)
{
    if (factoryPreset(p))
        return true;
    if (!p.startsWith(QStringLiteral("custom:")) || p.size() != 7 + 32)
        return false;
    for (const QChar c : p.mid(7))
        if (!((c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))))
            return false;
    return true;
}

// A preset key of the engine's live state: also "unsaved".
bool validLiveKey(const QString& p)
{
    return validPreset(p) || p == QStringLiteral("unsaved");
}

QString lastLine(const QByteArray& text)
{
    const QStringList lines =
        QString::fromUtf8(text).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    return lines.isEmpty() ? QString() : lines.last().trimmed();
}

} // namespace

CiaynController::CiaynController(Config config, AppSettings* settings, QObject* parent)
    : QObject(parent)
    , config_(std::move(config))
    , settings_(settings)
{
    if (settings_ != nullptr)
        selectedPreset_ = settings_->preferredPreset();
    connect(&statusProc_, &HelperProcess::finished, this, &CiaynController::onStatusFinished);
    connect(&commandProc_, &HelperProcess::finished, this, &CiaynController::onCommandFinished);
    connect(&infoProc_, &HelperProcess::finished, this, &CiaynController::onPresetInfoFinished);
    poll_.setInterval(config_.pollIntervalMs);
    connect(&poll_, &QTimer::timeout, this, &CiaynController::refresh);
    checkHelper();
    if (config_.autoPoll) {
        poll_.start();
        QTimer::singleShot(0, this, &CiaynController::refresh);
    }
}

CiaynController::~CiaynController()
{
    // Deliberately nothing: closing the GUI never stops routing.
    if (g_instance == this)
        g_instance = nullptr;
}

CiaynController* CiaynController::create(QQmlEngine*, QJSEngine*)
{
    Q_ASSERT(g_instance != nullptr);
    QJSEngine::setObjectOwnership(g_instance, QJSEngine::CppOwnership);
    return g_instance;
}

void CiaynController::setInstance(CiaynController* instance) { g_instance = instance; }

QString CiaynController::version() const { return QStringLiteral(CIAYN_VERSION); }

// ---------------------------------------------------------------- state

CiaynController::RoutingState CiaynController::routingState() const noexcept
{
    if (commandProc_.isRunning() && transitional_ != RoutingUnknown)
        return transitional_;
    if (!helperAvailable_ || statusError_)
        return hasStatus_ ? RoutingError : RoutingUnknown;
    if (!status_.valid)
        return RoutingUnknown;
    if (status_.hasSafety) {
        // M19: the helper's safety state decides; "processing" (Active) only
        // when the engine's output latch is open behind an effective guard.
        const QString& s = status_.safety;
        if (s == QStringLiteral("off"))
            return status_.guardInstalled ? RoutingOff : RoutingGuardMissing;
        if (s == QStringLiteral("arming"))
            return RoutingSecuring;
        if (s == QStringLiteral("stopping"))
            return RoutingStopping;
        if (s == QStringLiteral("starting"))
            return RoutingStarting;
        if (s == QStringLiteral("ready-idle"))
            return RoutingReadyIdle;
        if (s == QStringLiteral("processing"))
            return RoutingActive;
        if (s == QStringLiteral("bypassed"))
            return RoutingBypassed;
        if (s == QStringLiteral("failed"))
            return RoutingFailed;
        if (s == QStringLiteral("guard-lost"))
            return RoutingGuardLost;
        return RoutingUnknown;   // unavailable (PipeWire) or unknown
    }
    if (pipewireState_ != PipeWireConnected)
        return RoutingUnknown;
    if (status_.running)
        return status_.bypassed ? RoutingBypassed : RoutingActive;
    return RoutingOff;
}

bool CiaynController::routingEnabled() const noexcept
{
    if (!status_.valid)
        return false;
    if (status_.hasSafety)
        return status_.safety != QStringLiteral("off")
               && (status_.safety != QStringLiteral("unavailable") || !status_.routingMode.isEmpty());
    return status_.running;
}

bool CiaynController::canStart() const noexcept
{
    if (!status_.valid || pipewireState_ != PipeWireConnected)
        return false;
    return status_.hasSafety ? status_.safety == QStringLiteral("off") : !status_.running;
}

bool CiaynController::canRetry() const noexcept
{
    // Retry re-runs the enable sequence of the recorded routing; a stray
    // gate without routing (failed, no mode) is fixed with Stop instead.
    return status_.valid && status_.hasSafety && !status_.routingMode.isEmpty()
           && (status_.safety == QStringLiteral("failed") || status_.safety == QStringLiteral("guard-lost"));
}

bool CiaynController::muted() const noexcept
{
    if (!status_.valid || !status_.hasSafety)
        return false;
    const QString& s = status_.safety;
    return s != QStringLiteral("off") && s != QStringLiteral("bypassed") && s != QStringLiteral("processing")
           && s != QStringLiteral("unavailable");
}

QString CiaynController::failureText() const
{
    if (!status_.valid || !status_.hasSafety || status_.failureStep.isEmpty())
        return {};
    return status_.failureDetail.isEmpty()
               ? status_.failureStep
               : QStringLiteral("%1: %2").arg(status_.failureStep, status_.failureDetail);
}

QString CiaynController::routingStateText() const
{
    switch (routingState()) {
    case RoutingOff:        return tr("Off");
    case RoutingActive:     return status_.hasSafety ? tr("Processing") : tr("Active");
    case RoutingSecuring:   return tr("Securing…");
    case RoutingReadyIdle:  return tr("Ready (no audio)");
    case RoutingFailed:     return tr("Failed — muted");
    case RoutingGuardLost:  return tr("Guard lost — muted");
    case RoutingGuardMissing: return tr("Off (guard not installed)");
    case RoutingBypassed:   return tr("Bypassed");
    case RoutingStarting:   return tr("Starting…");
    case RoutingStopping:   return tr("Stopping…");
    case RoutingRestarting: return tr("Restarting…");
    case RoutingError:      return tr("Status unavailable");
    case RoutingUnknown:    break;
    }
    return pipewireState_ == PipeWireUnavailable ? tr("PipeWire unavailable") : tr("Unknown");
}

QVariantMap CiaynController::currentOutput() const
{
    return status_.hasCurrentOutput ? status_.currentOutput.toVariant() : QVariantMap{};
}

QVariantList CiaynController::outputs() const
{
    QVariantList list;
    for (const OutputDevice& d : status_.outputs)
        list << d.toVariant();
    return list;
}

double CiaynController::latencyMs() const noexcept
{
    if (status_.latencySamples < 0 || status_.sampleRate <= 0)
        return -1.0;
    return 1000.0 * status_.latencySamples / status_.sampleRate;
}

QString CiaynController::displayedPreset() const
{
    // The effect pages show what actually runs; otherwise the next preset.
    if (routingRunning() && validLiveKey(runningPreset()))
        return runningPreset();
    return selectedPreset_;
}

// ---------------------------------------------------------------- arguments

QStringList CiaynController::baseArguments() const
{
    QStringList a = config_.helperTestArgs;
    if (!config_.audioBinaryPath.isEmpty())
        a << QStringLiteral("--binary") << config_.audioBinaryPath;
    return a;
}

QStringList CiaynController::statusArguments() const
{
    return config_.helperTestArgs + QStringList{QStringLiteral("status"), QStringLiteral("--json")};
}

QStringList CiaynController::retryArguments() const
{
    return baseArguments() << QStringLiteral("retry");
}

QStringList CiaynController::guardInstallArguments() const
{
    return config_.helperTestArgs + QStringList{QStringLiteral("guard"), QStringLiteral("install")};
}

QStringList CiaynController::enableArguments(const QString& preset) const
{
    QStringList a = baseArguments();
    a << QStringLiteral("enable");
    // Empty: the helper's default (the startup selection, M17).
    if (!preset.isEmpty())
        a << QStringLiteral("--preset") << preset;
    if (!config_.presetDir.isEmpty())
        a << QStringLiteral("--preset-dir") << config_.presetDir;
    return a;
}

QStringList CiaynController::disableArguments() const
{
    return config_.helperTestArgs + QStringList{QStringLiteral("disable")};
}

QStringList CiaynController::bypassArguments(bool on) const
{
    return config_.helperTestArgs + QStringList{QStringLiteral("bypass"), on ? QStringLiteral("on") : QStringLiteral("off")};
}

QStringList CiaynController::restartArguments(const QString& preset) const
{
    QStringList a = baseArguments();
    a << QStringLiteral("restart") << QStringLiteral("--preset") << preset;
    if (!config_.presetDir.isEmpty())
        a << QStringLiteral("--preset-dir") << config_.presetDir;
    return a;
}

QStringList CiaynController::presetInfoArguments(const QString& preset, int rate) const
{
    QStringList a = baseArguments();
    a << QStringLiteral("preset-info") << QStringLiteral("--preset") << preset
      << QStringLiteral("--rate") << QString::number(rate);
    return a;
}

// ---------------------------------------------------------------- status

bool CiaynController::checkHelper()
{
    const QFileInfo fi(config_.helperPath);
    const bool ok = !config_.helperPath.isEmpty() && fi.isFile() && fi.isExecutable();
    if (ok != helperAvailable_) {
        helperAvailable_ = ok;
        emit statusChanged();
    }
    if (!ok)
        setError(tr("Routing helper not found or not executable: %1")
                     .arg(config_.helperPath.isEmpty() ? tr("(no path)") : config_.helperPath));
    return ok;
}

void CiaynController::refresh()
{
    if (!checkHelper())
        return;
    if (statusProc_.isRunning()) {
        refreshQueued_ = true;   // never overlap status requests
        return;
    }
    refreshQueued_ = false;
    statusProc_.start(config_.helperPath, statusArguments(), config_.statusTimeoutMs);
}

void CiaynController::onStatusFinished(const HelperResult& result)
{
    const bool parsable = result.outcome == HelperResult::Outcome::Finished
                          && (result.exitCode == kStatusExitHealthy
                              || result.exitCode == kStatusExitIssues
                              || result.exitCode == kStatusExitNoPipeWire);
    RoutingStatus s;
    if (parsable)
        s = parseStatus(result.standardOutput);

    hasStatus_ = true;
    if (parsable && s.valid) {
        const bool wasError = statusError_;
        statusError_ = false;
        status_ = s;
        pipewireState_ = s.pipewireAvailable ? PipeWireConnected : PipeWireUnavailable;
        lastUpdated_ = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
        if (wasError && lastError_.startsWith(tr("Status")))
            clearError();
    } else {
        statusError_ = true;
        status_ = RoutingStatus{};
        pipewireState_ = PipeWireUnknown;
        setError(parsable ? tr("Status: %1").arg(s.parseError)
                          : result.describeFailure(tr("Status request")));
    }
    emit statusChanged();
    emit presetChanged();   // displayedPreset depends on the running preset
    emit statusReceived();
    requestPresetInfo();
    if (refreshQueued_)
        refresh();
}

// ---------------------------------------------------------------- commands

bool CiaynController::startCommand(const QString& command, const QStringList& args,
                                   RoutingState transitional, const QString& description)
{
    if (commandProc_.isRunning()) {
        setError(tr("Another operation is still running: %1").arg(operation_));
        return false;
    }
    if (!checkHelper())
        return false;
    commandName_ = command;
    transitional_ = transitional;
    operation_ = description;
    lastError_.clear();
    commandProc_.start(config_.helperPath, args, config_.commandTimeoutMs);
    addActivity(description, false);
    emit operationChanged();
    emit statusChanged();
    return true;
}

void CiaynController::enableRouting()
{
    if (pipewireState_ == PipeWireUnavailable) {
        setError(tr("Cannot enable routing: PipeWire is not available."));
        return;
    }
    if (status_.valid && status_.hasSafety && !status_.guardInstalled) {
        emit guardInstallRequested();       // never installed silently
        return;
    }
    if (status_.valid && status_.hasSafety && settings_ != nullptr && !settings_->routingIntroAccepted()) {
        emit startConfirmationRequested();  // first start: explain the brief mute
        return;
    }
    // With user presets (M17) the engine reads the startup selection itself.
    const QString preset = startupHandler_ ? QString() : selectedPreset_;
    commandPreset_ = preset;
    startCommand(QStringLiteral("enable"), enableArguments(preset), RoutingStarting,
                 preset.isEmpty() ? tr("Enabling routing (startup preset)…")
                                  : tr("Enabling routing (%1 preset)…").arg(preset));
}

void CiaynController::confirmStart()
{
    if (settings_ != nullptr)
        settings_->setRoutingIntroAccepted(true);
    enableRouting();
}

void CiaynController::installGuard()
{
    startAfterGuard_ = true;
    startCommand(QStringLiteral("guard-install"), guardInstallArguments(), RoutingUnknown,
                 tr("Installing the CiAYN gate guard…"));
}

void CiaynController::retry()
{
    startCommand(QStringLiteral("retry"), retryArguments(), RoutingSecuring,
                 tr("Retrying: securing routing (applications stay muted)…"));
}

void CiaynController::disableRouting()
{
    startCommand(QStringLiteral("disable"), disableArguments(), RoutingStopping,
                 tr("Stopping routing…"));
}

void CiaynController::setBypass(bool on)
{
    if (!routingRunning() && !bypassed()) {
        setError(tr("Bypass needs active routing."));
        return;
    }
    startCommand(on ? QStringLiteral("bypass-on") : QStringLiteral("bypass-off"),
                 bypassArguments(on), routingState(),
                 on ? tr("Bypassing CiAYN…") : tr("Routing through CiAYN again…"));
}

void CiaynController::requestPreset(const QString& preset)
{
    if (!validPreset(preset)) {
        setError(tr("Unknown preset: %1").arg(preset));
        return;
    }
    if (routingRunning() && preset != runningPreset()) {
        if (livePresetHandler_ && livePresetHandler_(preset))
            return;   // loaded live through the runtime control API
        pendingPreset_ = preset;
        emit presetChanged();
        emit presetConfirmationRequested(preset);
        return;
    }
    if (startupHandler_) {
        // M17: the next start uses the startup selection of the preset store.
        if (!startupHandler_(preset))
            return;
        setStartupSelection(preset);
        return;
    }
    if (preset != selectedPreset_) {
        selectedPreset_ = preset;
        if (settings_ != nullptr)
            settings_->setPreferredPreset(preset);
        emit presetChanged();
        requestPresetInfo();
    }
}

void CiaynController::setStartupSelection(const QString& selection)
{
    if (!validPreset(selection) || selection == selectedPreset_)
        return;
    selectedPreset_ = selection;
    emit presetChanged();
    requestPresetInfo();
}

void CiaynController::confirmPresetChange()
{
    if (pendingPreset_.isEmpty())
        return;
    const QString preset = pendingPreset_;
    commandPreset_ = preset;
    if (startCommand(QStringLiteral("restart"), restartArguments(preset), RoutingRestarting,
                     tr("Restarting routing with the %1 preset…").arg(preset))) {
        pendingPreset_.clear();
        emit presetChanged();
    }
}

void CiaynController::cancelPresetChange()
{
    if (pendingPreset_.isEmpty())
        return;
    pendingPreset_.clear();
    emit presetChanged();
}

void CiaynController::onCommandFinished(const HelperResult& result)
{
    const QString command = commandName_;
    const bool ok = result.ok();
    transitional_ = RoutingUnknown;
    operation_.clear();
    if (ok) {
        lastMessage_ = lastLine(result.standardOutput);
        if (lastMessage_.isEmpty())
            lastMessage_ = tr("Done.");
        if (command == QStringLiteral("restart") || command == QStringLiteral("enable")) {
            if (!startupHandler_ && !commandPreset_.isEmpty() && selectedPreset_ != commandPreset_) {
                selectedPreset_ = commandPreset_;
                if (settings_ != nullptr)
                    settings_->setPreferredPreset(commandPreset_);
                emit presetChanged();
            }
            if (command == QStringLiteral("restart"))
                lastMessage_ += tr(" A routing bypass does not survive the restart.");
        }
        addActivity(lastMessage_, false);
    } else {
        setError(result.describeFailure(tr("Command '%1'").arg(command)));
    }
    const bool continueStart = command == QStringLiteral("guard-install") && ok && startAfterGuard_;
    if (command == QStringLiteral("guard-install"))
        startAfterGuard_ = false;
    emit operationChanged();
    emit statusChanged();
    emit commandFinished(command, ok);
    refresh();
    if (continueStart) {
        status_.guardInstalled = true;   // until the next status confirms it
        enableRouting();                 // the first-start confirmation, if due
    }
}

// ---------------------------------------------------------------- preset info

void CiaynController::setLiveState(const QString& preset, const QString& valuesJson)
{
    const QString p = validLiveKey(preset) ? preset : QString();
    if (p == runningPresetOverride_ && valuesJson == liveInfoValues_ && p == liveInfoPreset_)
        return;
    const bool presetChangedNow = p != runningPresetOverride_;
    runningPresetOverride_ = p;
    liveInfoPreset_ = p;
    liveInfoValues_ = p.isEmpty() ? QString() : valuesJson;
    if (presetChangedNow) {
        emit statusChanged();
        emit presetChanged();
    }
    requestPresetInfo();
}

void CiaynController::noteLivePreset(const QString& preset)
{
    if (!validPreset(preset))
        return;
    if (!startupHandler_ && preset != selectedPreset_) {
        selectedPreset_ = preset;
        if (settings_ != nullptr)
            settings_->setPreferredPreset(preset);
    }
    if (pendingPreset_ == preset)
        pendingPreset_.clear();
    addActivity(tr("Preset %1 loaded into the running engine").arg(preset), false);
    emit presetChanged();
}

void CiaynController::requestPresetInfo()
{
    const QString preset = displayedPreset();
    const int rate = status_.sampleRate > 0 ? status_.sampleRate : 48000;
    // With runtime control, the values in effect (not only the preset's).
    const bool live = routingRunning() && !liveInfoValues_.isEmpty() && preset == liveInfoPreset_;
    QString values = live ? liveInfoValues_ : QString();
    // A custom preset (routing off, or not connected): its saved values on
    // top of neutral (a complete set, so the base does not matter).
    if (!live && !factoryPreset(preset) && customValues_)
        values = customValues_(preset);
    if (!factoryPreset(preset) && values.isEmpty()) {
        presetInfo_.clear();
        presetInfoLive_ = false;
        presetInfoError_ = tr("The values of this preset are not available.");
        presetInfoKey_.clear();
        emit presetInfoChanged();
        return;
    }
    const QString key = preset + QLatin1Char('@') + QString::number(rate) + QLatin1Char('|') + values;
    if (key == presetInfoKey_ || !helperAvailable_)
        return;
    if (infoProc_.isRunning()) {
        presetInfoQueued_ = true;
        return;
    }
    presetInfoQueued_ = false;
    presetInfoKey_ = key;
    presetInfoRequestLive_ = live;
    QStringList args = presetInfoArguments(factoryPreset(preset) ? preset : QStringLiteral("neutral"), rate);
    if (!values.isEmpty())
        args << QStringLiteral("--values") << values;
    infoProc_.start(config_.helperPath, args, config_.statusTimeoutMs);
}

void CiaynController::onPresetInfoFinished(const HelperResult& result)
{
    if (result.ok()) {
        const QJsonDocument doc = QJsonDocument::fromJson(result.standardOutput);
        if (doc.isObject()) {
            presetInfo_ = doc.object().toVariantMap();
            presetInfoError_.clear();
            presetInfoLive_ = presetInfoRequestLive_;
        } else {
            presetInfo_.clear();
            presetInfoLive_ = false;
            presetInfoError_ = tr("Preset information is not valid JSON.");
        }
    } else {
        presetInfo_.clear();
        presetInfoLive_ = false;
        presetInfoError_ = result.describeFailure(tr("Preset information"));
        presetInfoKey_.clear();   // retry at the next status update
    }
    emit presetInfoChanged();
    if (presetInfoQueued_)
        requestPresetInfo();
}

// ---------------------------------------------------------------- messages

void CiaynController::setError(const QString& error)
{
    if (error == lastError_)
        return;   // repeated poll failures are reported once
    lastError_ = error;
    addActivity(error, true);
    emit operationChanged();
}

void CiaynController::clearError()
{
    if (lastError_.isEmpty())
        return;
    lastError_.clear();
    emit operationChanged();
}

void CiaynController::addActivity(const QString& text, bool error)
{
    activity_.prepend(QVariantMap{
        {QStringLiteral("time"), QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"))},
        {QStringLiteral("text"), text},
        {QStringLiteral("error"), error}});
    while (activity_.size() > kMaxActivity)
        activity_.removeLast();
}

} // namespace ciayn::gui
