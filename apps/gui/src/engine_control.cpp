// SPDX-License-Identifier: GPL-3.0-or-later
#include "engine_control.h"

#include "ciayn_controller.h"
#include "param_validation.h"
#include "preset_manager.h"

#include <QJSEngine>
#include <QJSValue>
#include <QJsonDocument>
#include <QQmlEngine>

#include <algorithm>
#include <cmath>

namespace ciayn::gui {

namespace {

EngineControl* g_instance = nullptr;

QJsonValue toJson(const QVariant& in)
{
    QVariant v = in;
    if (v.metaType() == QMetaType::fromType<QJSValue>())
        v = v.value<QJSValue>().toVariant();
    return QJsonValue::fromVariant(v);
}

bool inProgress(EngineControl::Ui ui)
{
    using Ui = EngineControl::Ui;
    return ui == Ui::Staged || ui == Ui::Queued || ui == Ui::Waiting || ui == Ui::Sending
           || ui == Ui::Pending || ui == Ui::Unknown;
}

} // namespace

EngineControl::EngineControl(Options options, QObject* parent)
    : QObject(parent)
    , options_(std::move(options))
{
    RuntimeClient::Options c = options_.client;
    c.name = QStringLiteral("control");
    control_ = new RuntimeClient(c, this);
    c.name = QStringLiteral("monitor");
    monitor_ = new RuntimeClient(c, this);
    for (RuntimeClient* client : {control_, monitor_}) {
        connect(client, &RuntimeClient::becameReady, this, [this, client] { onClientReady(client); });
        connect(client, &RuntimeClient::connectionLost, this,
                [this, client](const QString&, bool had) { onClientLost(client, had); });
        connect(client, &RuntimeClient::stateChanged, this, &EngineControl::updateConnection);
    }
    sendHold_.setSingleShot(true);
    connect(&sendHold_, &QTimer::timeout, this, &EngineControl::pump);
    eqThrottle_.setSingleShot(true);
    eqThrottle_.setInterval(options_.eqThrottleMs);
    connect(&eqThrottle_, &QTimer::timeout, this, &EngineControl::pump);
    retry_.setSingleShot(true);
    connect(&retry_, &QTimer::timeout, this, &EngineControl::pump);
    statusTimer_.setInterval(options_.statusIntervalMs);
    statusTimer_.setTimerType(Qt::PreciseTimer);   // 10 Hz meter: no coarse slack
    connect(&statusTimer_, &QTimer::timeout, this, &EngineControl::pollStatus);
    ticketTimer_.setInterval(options_.ticketPollMs);
    connect(&ticketTimer_, &QTimer::timeout, this, &EngineControl::pollTickets);
    keepalive_.setInterval(options_.keepaliveMs);
    connect(&keepalive_, &QTimer::timeout, this, [this] {
        // The engine drops clients idle for 60 s; keep the control
        // connection open so the next edit does not wait for a reconnect.
        if (control_->ready() && !inFlight_ && control_->outstanding() == 0)
            control_->request(QStringLiteral("get_status"), {}, [](const RuntimeResponse&) {});
    });
}

EngineControl::~EngineControl()
{
    if (g_instance == this)
        g_instance = nullptr;
}

EngineControl* EngineControl::create(QQmlEngine*, QJSEngine*)
{
    Q_ASSERT(g_instance != nullptr);
    QJSEngine::setObjectOwnership(g_instance, QJSEngine::CppOwnership);
    return g_instance;
}

void EngineControl::setInstance(EngineControl* instance)
{
    g_instance = instance;
}

EngineControl* EngineControl::instance()
{
    return g_instance;
}

// ---------------------------------------------------------------- wiring

void EngineControl::attachController(CiaynController* controller)
{
    controller_ = controller;
    if (controller_ == nullptr)
        return;
    connect(controller_, &CiaynController::statusChanged, this, [this] {
        if (socketOverride_.isEmpty())
            setSocketPath(controller_->controlSocket());
        updateConnection();
    });
    controller_->setLivePresetHandler([this](const QString& preset) {
        if (preset.startsWith(QStringLiteral("custom:")))
            return loadCustom(preset.mid(7)).value(QStringLiteral("ok")).toBool();
        return loadPreset(preset);
    });
    if (socketOverride_.isEmpty())
        setSocketPath(controller_->controlSocket());
}

void EngineControl::setPresetManager(PresetManager* manager)
{
    presets_ = manager;
    if (presets_ != nullptr)
        connect(presets_, &PresetManager::changed, this, [this] { checkActivePresetExists(); });
}

void EngineControl::setSocketOverride(const QString& path)
{
    socketOverride_ = path;
    if (!path.isEmpty())
        setSocketPath(path);
}

void EngineControl::setSocketPath(const QString& path)
{
    if (path == socketPath_)
        return;
    socketPath_ = path;
    control_->setPath(path);
    monitor_->setPath(path);
    updateConnection();
}

// ---------------------------------------------------------------- connection

QString EngineControl::connectionText() const
{
    switch (connection_) {
    case Unavailable:
        if (controller_ != nullptr && controller_->routingRunning())
            return tr("Runtime control unavailable (the engine was started without a control socket)");
        return tr("Engine not running");
    case Disconnected:
        return control_->lastError().isEmpty()
                   ? tr("Not connected to the audio engine")
                   : tr("Not connected to the audio engine (%1)").arg(control_->lastError());
    case Connecting:
        return tr("Connecting to the audio engine…");
    case Connected:
        return registryLoaded_ ? tr("Connected") : tr("Connecting to the audio engine…");
    case Unsupported:
        return control_->state() == RuntimeClient::State::Unsupported ? control_->lastError()
                                                                      : monitor_->lastError();
    }
    return {};
}

void EngineControl::updateConnection()
{
    Connection c = Disconnected;
    using S = RuntimeClient::State;
    if (socketPath_.isEmpty())
        c = Unavailable;
    else if (control_->state() == S::Unsupported || monitor_->state() == S::Unsupported)
        c = Unsupported;
    else if (control_->ready() && monitor_->ready() && control_->instanceId() == monitor_->instanceId()
             && control_->instanceId() == instance_)
        c = Connected;
    else if (control_->state() != S::Disconnected || monitor_->state() != S::Disconnected)
        c = Connecting;
    const bool wasConnected = connected();
    if (c != Connected)
        registryLoaded_ = false;   // re-read after every reconnect
    if (c == connection_ && wasConnected == connected())
        return;
    connection_ = c;
    if (c == Connected) {
        statusTimer_.start();
        ticketTimer_.start();
        keepalive_.start();
    } else {
        statusTimer_.stop();
        ticketTimer_.stop();
        keepalive_.stop();
    }
    emit connectionChanged();
    bump();
    publishLiveState();
}

void EngineControl::onClientReady(RuntimeClient* client)
{
    RuntimeClient* other = client == control_ ? monitor_ : control_;
    const QString id = client->instanceId();
    if (other->ready() && other->instanceId() != id) {
        // A restart between the two connects: the other connection talks
        // to the old process. Reconnect it; nothing is tracked until the
        // two agree.
        other->reconnect(tr("engine instance changed"));
        updateConnection();
        return;
    }
    if (!other->ready()) {
        updateConnection();
        return;
    }
    // Both connections talk to the same process.
    if (id.isEmpty() || id != instance_)
        instanceChanged(id);
    updateConnection();
    detachChecked_.clear();   // re-check the active preset after a reconnect
    if (!detachPending_.isEmpty() && client == control_)
        detach(detachPending_);   // idempotent: resent after an unknown outcome
    requestParameters();
    pollStatus();
    pollTickets();   // same instance: recover open tickets
}

void EngineControl::instanceChanged(const QString& newInstance)
{
    const bool hadInstance = !instance_.isEmpty() || !tickets_.isEmpty();
    for (auto it = params_.begin(); it != params_.end(); ++it) {
        Param& p = it.value();
        const bool affected = p.ticket != 0 || p.ui == Ui::Uncertain || inProgress(p.ui);
        p.ticket = 0;
        p.requested = QJsonValue();
        if (affected && hadInstance)
            setUi(it.key(), Ui::Restarted, tr("Unknown — the engine restarted"));
    }
    // Old associations are discarded: never queried, never matched against
    // the new process's ticket ids; nothing queued is replayed.
    tickets_.clear();
    ownTickets_.clear();
    liveQueue_ = QJsonObject();
    eqQueue_.clear();
    priority_.clear();
    if (confirmMutation_) {
        confirmMutation_.reset();
        confirmation_.clear();
        emit confirmationChanged();
    }
    hadUncertain_ = false;
    lastIssued_ = -1;
    ownTicketsSinceStatus_ = 0;
    registryLoaded_ = false;
    instance_ = newInstance;
    if (hadInstance)
        setNotice(tr("The audio engine restarted: its current values are shown."), false);
    bump();
}

void EngineControl::onClientLost(RuntimeClient* client, bool hadOutstanding)
{
    Q_UNUSED(client);
    Q_UNUSED(hadOutstanding);
    // Changes not yet sent are dropped, not replayed onto an engine state
    // the user has not seen.
    if (!liveQueue_.isEmpty() || !eqQueue_.isEmpty() || !priority_.isEmpty()) {
        QStringList ids = liveQueue_.keys();
        ids += eqQueue_.keys();
        for (const Mutation& m : std::as_const(priority_))
            ids += wholePreset(m.kind) ? allIds() : m.values.keys();
        liveQueue_ = QJsonObject();
        eqQueue_.clear();
        priority_.clear();
        markUncertain(ids, true);
        hadUncertain_ = true;
    }
    for (auto it = params_.begin(); it != params_.end(); ++it)
        if (it.value().ui == Ui::Pending)
            setUi(it.key(), Ui::Unknown, tr("Unknown — connection lost"));
    for (auto& t : tickets_)
        t.pollOutstanding = false;
    if (confirmMutation_) {
        confirmMutation_.reset();
        confirmation_.clear();
        emit confirmationChanged();
    }
    updateConnection();
    bump();
}

// ---------------------------------------------------------------- monitor

void EngineControl::pollStatus()
{
    if (!monitor_->ready())
        return;
    if (statusOutstanding_) {
        statusDue_ = true;   // sent when the outstanding one is answered
        return;
    }
    statusOutstanding_ = true;
    statusDue_ = false;
    const QString inst = monitor_->instanceId();
    monitor_->request(QStringLiteral("get_status"), {}, [this, inst](const RuntimeResponse& r) {
        statusOutstanding_ = false;
        if (r.ok && inst == instance_)
            onStatus(r.result);
        if (statusDue_ && !r.transportFailure)
            pollStatus();
    });
}

void EngineControl::requestParameters()
{
    if (!monitor_->ready())
        return;
    if (paramsOutstanding_) {
        paramsQueued_ = true;
        return;
    }
    paramsOutstanding_ = true;
    paramsQueued_ = false;
    const QString inst = monitor_->instanceId();
    monitor_->request(QStringLiteral("get_parameters"), {}, [this, inst](const RuntimeResponse& r) {
        paramsOutstanding_ = false;
        if (r.ok && inst == instance_)
            onParameters(r.result);
        if (paramsQueued_)
            requestParameters();
    });
}

void EngineControl::refresh()
{
    requestParameters();
    pollStatus();
}

void EngineControl::onStatus(const QJsonObject& s)
{
    const bool wasReconfiguring = reconfiguring();
    status_ = s;
    // Another client's change: more tickets issued than our own requests
    // explain (only judged with no mutation of ours in flight).
    const qint64 issued = s.value(QStringLiteral("tickets")).toObject().value(QStringLiteral("issued")).toInteger(-1);
    if (!inFlight_ && issued >= 0) {
        if (lastIssued_ >= 0 && issued - lastIssued_ > ownTicketsSinceStatus_)
            requestParameters();
        lastIssued_ = issued;
        ownTicketsSinceStatus_ = 0;
    }
    updateStatusInterval();
    if (engineState() == QStringLiteral("suspended")) {
        for (auto it = params_.begin(); it != params_.end(); ++it)
            if (it.value().ui == Ui::Pending)
                setUi(it.key(), Ui::Pending, tr("Pending — nothing is playing; applies when audio resumes"));
    }
    if (wasReconfiguring != reconfiguring())
        bump();
    if (reconfigureReport_ && !reconfiguring()) {
        const auto [before, after] = *reconfigureReport_;
        reconfigureReport_.reset();
        const double ms = s.value(QStringLiteral("reconfigure")).toObject().value(QStringLiteral("last_ms")).toDouble(-1);
        const int rate = sampleRate();
        QString text = tr("Reconfigured");
        if (ms >= 0)
            text += tr(" in %1 ms").arg(ms, 0, 'f', 1);
        if (after >= 0 && rate > 0)
            text += tr("; latency %1 → %2 samples (%3 ms)").arg(before).arg(after).arg(1000.0 * after / rate, 0, 'f', 2);
        setNotice(text + QLatin1Char('.'), false);
    }
    emit statusChanged();
    publishLiveState();
    checkActivePresetExists();
    if (!reconfiguring())
        pump();
}

void EngineControl::onParameters(const QJsonObject& result)
{
    QStringList order;
    for (const QJsonValue& v : result.value(QStringLiteral("parameters")).toArray()) {
        QJsonObject meta = v.toObject();
        const QString id = meta.value(QStringLiteral("id")).toString();
        if (id.isEmpty())
            continue;
        order << id;
        Param& p = params_[id];
        p.engineValue = meta.value(QStringLiteral("value"));
        p.engineState = meta.value(QStringLiteral("state")).toString();
        meta.remove(QStringLiteral("value"));
        meta.remove(QStringLiteral("state"));
        p.meta = meta;
        if (p.ui == Ui::Uncertain)
            setUi(id, Ui::Uncertain,
                  p.engineState == QStringLiteral("pending")
                      ? tr("Outcome unknown — engine state refreshed (the engine reports it pending)")
                      : tr("Outcome unknown — engine state refreshed"));
    }
    for (const QString& gone : order_)
        if (!order.contains(gone))
            params_.remove(gone);
    order_ = order;
    // get_parameters also reports the preset; keep it with the status.
    status_.insert(QStringLiteral("preset"), result.value(QStringLiteral("preset")));
    status_.insert(QStringLiteral("preset_modified"), result.value(QStringLiteral("preset_modified")));
    const bool was = connected();
    registryLoaded_ = true;
    if (was != connected())
        emit connectionChanged();
    emit statusChanged();
    bump();
    publishLiveState();
    pump();
}

void EngineControl::pollTickets()
{
    if (!monitor_->ready() || monitor_->instanceId() != instance_ || control_->instanceId() != instance_)
        return;
    const int interval = engineState() == QStringLiteral("suspended") ? options_.suspendedTicketPollMs
                                                                       : options_.ticketPollMs;
    const QString prefix = instance_ + QLatin1Char('/');
    for (auto it = tickets_.begin(); it != tickets_.end(); ++it) {
        Ticket& t = it.value();
        if (!it.key().startsWith(prefix) || t.pollOutstanding)
            continue;
        if (t.lastPoll.isValid() && t.lastPoll.elapsed() < interval)
            continue;
        const QString key = it.key();
        const QString inst = instance_;
        const qint64 tid = key.mid(prefix.size()).toLongLong();
        t.pollOutstanding = true;
        t.lastPoll.start();
        monitor_->request(QStringLiteral("get_ticket"), {{QStringLiteral("ticket"), tid}},
                          [this, key, inst](const RuntimeResponse& r) {
                              auto f = tickets_.find(key);
                              if (f != tickets_.end())
                                  f->pollOutstanding = false;
                              if (r.ok && inst == instance_)
                                  onTicket(r.result, inst);
                          });
    }
}

void EngineControl::onTicket(const QJsonObject& t, const QString& instance)
{
    const quint64 tid = static_cast<quint64>(t.value(QStringLiteral("ticket")).toInteger());
    const QString key = ticketKey(instance, tid);
    const auto it = tickets_.find(key);
    if (it == tickets_.end() || instance != instance_)
        return;   // not ours, or from a discarded instance
    const Ticket tk = it.value();
    const QString state = t.value(QStringLiteral("state")).toString();
    QStringList mine;
    for (auto p = params_.begin(); p != params_.end(); ++p)
        if (p.value().ticket == tid)
            mine << p.key();

    if (state == QStringLiteral("pending")) {
        const QString msg = tk.kind == Kind::Reconfigure || wholePreset(tk.kind)
                                ? tr("Reconfiguring…")
                            : engineState() == QStringLiteral("suspended")
                                ? tr("Pending — nothing is playing; applies when audio resumes")
                                : tr("Pending");
        // The control and monitor connections drop separately: after one of
        // them is lost (onClientLost marked these Unknown, connected() is
        // false) a poll answered on the other must not make them look
        // pending again. They stay Unknown until the engine is reachable;
        // the ticket is kept and polled again after the reconnect.
        for (const QString& id : mine)
            if (connected() || params_.value(id).ui != Ui::Unknown)
                setUi(id, Ui::Pending, msg);
        bump();
        return;
    }

    tickets_.erase(it);
    if (state == QStringLiteral("applied")) {
        const QJsonObject values = t.value(QStringLiteral("values")).toObject();
        for (auto v = values.begin(); v != values.end(); ++v)
            if (params_.contains(v.key()))
                params_[v.key()].engineValue = v.value();
        const int latency = t.value(QStringLiteral("latency_samples")).toInt(-1);
        QString msg = tr("Applied");
        if (tk.latencyBefore >= 0 && latency >= 0 && latency != tk.latencyBefore)
            msg = tr("Applied — latency %1 → %2 samples").arg(tk.latencyBefore).arg(latency);
        for (const QString& id : mine) {
            params_[id].requested = QJsonValue();
            params_[id].ticket = 0;
            setUi(id, Ui::Applied, msg);
        }
        if (wholePreset(tk.kind)) {
            setNotice(tr("Preset %1 loaded into the running engine (no restart).").arg(tk.preset), false);
            if (controller_ != nullptr && tk.kind == Kind::Preset)
                controller_->noteLivePreset(tk.preset);
        } else if (tk.kind == Kind::Reconfigure) {
            // Reported with the duration from the next status (last_ms).
            reconfigureReport_ = {tk.latencyBefore, latency};
        }
    } else if (state == QStringLiteral("superseded")) {
        bool own = true;
        for (const QJsonValue& b : t.value(QStringLiteral("superseded_by")).toArray())
            own = own && ownTickets_.contains(ticketKey(instance, static_cast<quint64>(b.toInteger())));
        for (const QJsonValue& v : t.value(QStringLiteral("params_applied")).toArray()) {
            const QString id = v.toString();
            if (mine.contains(id)) {
                params_[id].requested = QJsonValue();
                params_[id].ticket = 0;
                setUi(id, Ui::Applied, tr("Applied"));
            }
        }
        for (const QJsonValue& v : t.value(QStringLiteral("params_superseded")).toArray()) {
            const QString id = v.toString();
            if (!mine.contains(id))
                continue;   // our newer ticket owns it (own supersession: normal progress)
            params_[id].requested = QJsonValue();
            params_[id].ticket = 0;
            if (own)
                setUi(id, Ui::Idle);
            else
                setUi(id, Ui::Superseded, tr("Changed by another client"));
        }
    } else if (state == QStringLiteral("rejected")) {
        const QJsonObject e = t.value(QStringLiteral("error")).toObject();
        const QString msg = tr("%1 — rolled back").arg(e.value(QStringLiteral("message")).toString());
        for (const QString& id : mine) {
            params_[id].requested = QJsonValue();
            params_[id].ticket = 0;
            setUi(id, Ui::Rejected, msg);
        }
        if (wholePreset(tk.kind) || tk.kind == Kind::Reconfigure)
            setNotice(msg, true);
    } else if (state == QStringLiteral("cancelled")) {
        const bool remain = t.value(QStringLiteral("values_remain_configured")).toBool();
        const QString msg = tr("Cancelled: %1%2")
                                .arg(t.value(QStringLiteral("reason")).toString(),
                                     remain ? tr(" (the value remains configured)") : QString());
        for (const QString& id : mine) {
            params_[id].requested = QJsonValue();
            params_[id].ticket = 0;
            setUi(id, Ui::Cancelled, msg);
        }
    } else {
        // expired / unknown: resolved, the values are re-read.
        for (const QString& id : mine) {
            params_[id].requested = QJsonValue();
            params_[id].ticket = 0;
            setUi(id, Ui::Idle);
        }
    }
    requestParameters();
    if (tk.kind == Kind::Reconfigure || wholePreset(tk.kind))
        pollStatus();
    bump();
}

// ---------------------------------------------------------------- sending

void EngineControl::pump()
{
    if (!connected() || inFlight_ || sendHold_.isActive() || retry_.isActive())
        return;
    if (reconfiguring()) {
        retry_.start(options_.retryMs);
        return;
    }
    Mutation m;
    if (!priority_.isEmpty()) {
        m = priority_.takeFirst();
    } else if (!liveQueue_.isEmpty()) {
        m.kind = Kind::Live;
        m.values = liveQueue_;
        liveQueue_ = QJsonObject();
    } else if (!eqQueue_.isEmpty() && !eqThrottle_.isActive()) {
        // Equalizer parameters are always sent alone.
        m.kind = Kind::Eq;
        const QString id = eqQueue_.firstKey();
        m.values.insert(id, eqQueue_.take(id));
    } else {
        return;
    }
    send(m);
}

void EngineControl::send(const Mutation& m)
{
    QJsonObject args;
    QString cmd;
    if (m.kind == Kind::Config) {
        cmd = QStringLiteral("load_config");
        args.insert(QStringLiteral("parameters"), m.values);
        args.insert(QStringLiteral("label"), m.label);
    } else if (m.kind == Kind::Preset) {
        cmd = QStringLiteral("load_preset");
        args.insert(QStringLiteral("preset"), m.preset);
    } else {
        cmd = QStringLiteral("set_parameters");
        QJsonArray changes;
        for (auto it = m.values.begin(); it != m.values.end(); ++it) {
            changes.append(QJsonObject{{QStringLiteral("param"), it.key()}, {QStringLiteral("value"), it.value()}});
            setUi(it.key(), Ui::Sending, m.kind == Kind::Reconfigure ? tr("Reconfiguring…") : tr("Sending…"));
        }
        args.insert(QStringLiteral("changes"), changes);
    }
    if (m.allowReconfigure)
        args.insert(QStringLiteral("allow_reconfigure"), true);
    const QString inst = control_->instanceId();
    Mutation sent = m;
    sent.latencyBefore = latencySamples();
    inFlight_ = sent;
    maxInFlight_ = std::max(maxInFlight_, 1);
    // Recorded as sent when written: a lost response is an uncertain
    // outcome, never "not sent".
    const quint64 id = control_->request(cmd, args, [this, m = sent, inst, cmd](const RuntimeResponse& r) {
        emit mutationAnswered(cmd, r.ok);
        onMutationResponse(m, r, inst);
    });
    if (id == 0) {
        inFlight_.reset();
        markUncertain(wholePreset(m.kind) ? allIds() : m.values.keys(), true);
        hadUncertain_ = true;
    }
    bump();
}

void EngineControl::onMutationResponse(const Mutation& m, const RuntimeResponse& r, const QString& inst)
{
    inFlight_.reset();
    const QStringList ids = wholePreset(m.kind) ? allIds() : m.values.keys();
    if (r.transportFailure) {
        // Uncertain outcome: never resent, no ticket invented.
        markUncertain(ids, true);
        hadUncertain_ = true;
        if (wholePreset(m.kind))
            setNotice(tr("Preset %1: outcome unknown (connection lost) — the engine's state is shown "
                         "after reconnecting.").arg(m.preset), true);
        bump();
        return;
    }
    sendHold_.start(options_.sendHoldMs);
    if (inst != instance_) {
        refresh();
        return;
    }
    if (r.ok) {
        const quint64 tid = static_cast<quint64>(r.result.value(QStringLiteral("ticket")).toInteger());
        const QString key = ticketKey(inst, tid);
        ownTickets_.insert(key, true);
        ++ownTicketsSinceStatus_;
        Ticket t;
        t.params = ids;
        t.kind = m.kind;
        t.preset = m.preset;
        t.latencyBefore = m.latencyBefore;
        t.lastPoll.start();
        tickets_.insert(key, t);
        for (const QString& id : ids) {
            auto p = params_.find(id);
            if (p == params_.end())
                continue;
            // The newest own ticket owns the parameter; an even newer queued
            // value keeps its "queued" state.
            p->ticket = tid;
            if (wholePreset(m.kind)) {
                p->requested = QJsonValue();
                setUi(id, Ui::Pending, tr("Loading preset…"));
            }
        }
        onTicket(r.result, inst);
        return;
    }
    // Refused by the engine: nothing changed.
    if (r.code == QStringLiteral("reconfigure_in_progress") || r.code == QStringLiteral("busy")) {
        if (m.kind == Kind::Live) {
            for (auto it = m.values.begin(); it != m.values.end(); ++it)
                if (!liveQueue_.contains(it.key()))
                    liveQueue_.insert(it.key(), it.value());
        } else if (m.kind == Kind::Eq) {
            for (auto it = m.values.begin(); it != m.values.end(); ++it)
                if (!eqQueue_.contains(it.key()))
                    eqQueue_.insert(it.key(), it.value());
        } else {
            priority_.prepend(m);
        }
        for (const QString& id : m.values.keys())
            setUi(id, Ui::Waiting, tr("Waiting for the engine…"));
        retry_.start(options_.retryMs);
        bump();
        return;
    }
    if (r.code == QStringLiteral("requires_reconfigure") && wholePreset(m.kind) && !m.allowReconfigure) {
        Mutation confirmed = m;
        confirmed.allowReconfigure = true;
        confirmMutation_ = confirmed;
        confirmation_ = QVariantMap{{QStringLiteral("kind"), QStringLiteral("preset")},
                                    {QStringLiteral("preset"), m.preset},
                                    {QStringLiteral("params"), r.params},
                                    {QStringLiteral("message"), r.message}};
        emit confirmationChanged();
        emit confirmationRequested(confirmation_);
        return;
    }
    const QString msg = r.message.isEmpty() ? r.code : tr("%1 (%2)").arg(r.message, r.code);
    if (wholePreset(m.kind)) {
        setNotice(tr("Preset %1 not loaded: %2").arg(m.preset, msg), true);
    } else {
        for (const QString& id : ids) {
            params_[id].requested = QJsonValue();
            setUi(id, Ui::Rejected, msg);
        }
    }
    bump();
}

void EngineControl::markUncertain(const QStringList& ids, bool reconnecting)
{
    for (const QString& id : ids) {
        auto p = params_.find(id);
        if (p == params_.end())
            continue;
        p->requested = QJsonValue();
        p->ticket = 0;
        setUi(id, Ui::Uncertain,
              reconnecting ? tr("Outcome unknown — reconnecting…") : tr("Outcome unknown — engine state refreshed"));
    }
}

// ---------------------------------------------------------------- QML API

QVariantMap EngineControl::param(const QString& id) const
{
    const auto it = params_.constFind(id);
    if (it == params_.constEnd())
        return {};
    const Param& p = it.value();
    QVariantMap m = p.meta.toVariantMap();
    const bool showRequested = !p.requested.isNull() && !p.requested.isUndefined() && inProgress(p.ui);
    m.insert(QStringLiteral("value"), (showRequested ? p.requested : p.engineValue).toVariant());
    m.insert(QStringLiteral("engineValue"), p.engineValue.toVariant());
    m.insert(QStringLiteral("engineState"), p.engineState);
    m.insert(QStringLiteral("ui"), uiName(p.ui));
    m.insert(QStringLiteral("message"), p.message);
    m.insert(QStringLiteral("reconfigure"), isReconfigure(p));
    m.insert(QStringLiteral("enabled"), connected() && !reconfiguring());
    m.insert(QStringLiteral("stale"), !connected());
    return m;
}

QString EngineControl::validate(const QString& id, const QVariant& value) const
{
    const auto it = params_.constFind(id);
    if (it == params_.constEnd())
        return tr("unknown parameter %1").arg(id);
    const Validation v = validateValue(it->meta, toJson(value), sampleRate());
    return v.ok ? QString() : v.message;
}

QString EngineControl::setValue(const QString& id, const QVariant& value, bool dragging)
{
    auto it = params_.find(id);
    if (it == params_.end())
        return tr("unknown parameter %1").arg(id);
    if (!connected())
        return tr("Not connected to the audio engine");
    Param& p = it.value();
    const QJsonValue v = toJson(value);
    const Validation check = validateValue(p.meta, v, sampleRate());
    if (!check.ok) {
        setUi(id, Ui::Invalid, tr("Not sent: %1").arg(check.message));
        bump();
        return check.message;
    }
    if (isReconfigure(p)) {
        if (v == p.engineValue) {
            p.requested = QJsonValue();
            setUi(id, Ui::Idle);
        } else {
            p.requested = v;
            setUi(id, Ui::Staged, tr("Not applied — Apply… reconfigures the engine"));
        }
        bump();
        return {};
    }
    if (!dragging && v == p.engineValue && (p.ui == Ui::Idle || p.ui == Ui::Applied))
        return {};
    p.requested = v;
    if (isEq(id)) {
        eqQueue_.insert(id, v);
        if (dragging) {
            if (!eqThrottle_.isActive())
                eqThrottle_.start();
        } else {
            eqThrottle_.stop();
        }
    } else {
        liveQueue_.insert(id, v);
    }
    setUi(id, Ui::Queued, tr("Sending…"));
    bump();
    pump();
    return {};
}

void EngineControl::endDrag(const QString& id)
{
    Q_UNUSED(id);
    eqThrottle_.stop();
    pump();
}

void EngineControl::applyStaged(const QString& id)
{
    const auto it = params_.constFind(id);
    if (it == params_.constEnd() || it->ui != Ui::Staged || !connected())
        return;
    Mutation m;
    m.kind = Kind::Reconfigure;
    m.values.insert(id, it->requested);
    m.allowReconfigure = true;
    confirmMutation_ = m;
    confirmation_ = QVariantMap{{QStringLiteral("kind"), QStringLiteral("parameter")},
                                {QStringLiteral("param"), id},
                                {QStringLiteral("unit"), it->meta.value(QStringLiteral("unit")).toString()},
                                {QStringLiteral("from"), it->engineValue.toVariant()},
                                {QStringLiteral("to"), it->requested.toVariant()},
                                {QStringLiteral("latencySamples"), latencySamples()}};
    emit confirmationChanged();
    emit confirmationRequested(confirmation_);
}

void EngineControl::discardStaged(const QString& id)
{
    auto it = params_.find(id);
    if (it == params_.end() || it->ui != Ui::Staged)
        return;
    it->requested = QJsonValue();
    setUi(id, Ui::Idle);
    bump();
}

bool EngineControl::loadPreset(const QString& preset)
{
    if (!connected())
        return false;
    Mutation m;
    m.kind = Kind::Preset;
    m.preset = preset;
    priority_.append(m);
    setNotice(tr("Loading preset %1…").arg(preset), false);
    pump();
    return true;
}

void EngineControl::confirm()
{
    if (!confirmMutation_)
        return;
    const Mutation m = *confirmMutation_;
    confirmMutation_.reset();
    confirmation_.clear();
    emit confirmationChanged();
    if (!connected()) {
        setNotice(tr("Not connected to the audio engine: nothing was sent."), true);
        return;
    }
    for (auto it = m.values.begin(); it != m.values.end(); ++it)
        setUi(it.key(), Ui::Queued, tr("Reconfiguring…"));
    priority_.append(m);
    bump();
    pump();
}

void EngineControl::cancelConfirmation()
{
    if (!confirmMutation_)
        return;
    const Mutation m = *confirmMutation_;
    confirmMutation_.reset();
    confirmation_.clear();
    emit confirmationChanged();
    if (wholePreset(m.kind)) {
        setNotice(tr("Preset change cancelled: nothing was sent."), false);
    } else {
        for (auto it = m.values.begin(); it != m.values.end(); ++it)
            discardStaged(it.key());
    }
}

QVariantMap EngineControl::suggestBand(const QVariant& bandsIn) const
{
    QList<double> f;
    for (const QJsonValue& b : toJson(bandsIn).toArray())
        f << b.toObject().value(QStringLiteral("frequency_hz")).toDouble();
    std::sort(f.begin(), f.end());
    const int rate = sampleRate() > 0 ? sampleRate() : 48000;
    const double hi = std::min(20000.0, 0.45 * rate);
    double freq = 1000.0;
    const bool near1k = std::any_of(f.begin(), f.end(), [](double x) { return std::fabs(std::log2(x / 1000.0)) < 0.5; });
    if (near1k) {
        QList<double> edges{20.0};
        for (double x : f)
            if (x > 20.0 && x < hi)
                edges << x;
        edges << hi;
        double best = -1;
        for (qsizetype i = 0; i + 1 < edges.size(); ++i) {
            const double gap = std::log2(edges[i + 1] / edges[i]);
            if (gap > best) {
                best = gap;
                freq = std::sqrt(edges[i] * edges[i + 1]);
            }
        }
        const double mag = std::pow(10.0, std::floor(std::log10(freq)) - 1);
        freq = std::round(freq / mag) * mag;
    }
    return QVariantMap{{QStringLiteral("frequency_hz"), freq},
                       {QStringLiteral("gain_db"), 0.0},
                       {QStringLiteral("bandwidth_octaves"), 1.0}};
}

void EngineControl::clearNotice()
{
    setNotice({}, false);
}

void EngineControl::updateStatusInterval()
{
    // setInterval() restarts a running timer: only when it changes.
    const int ms = meterActive_ || reconfiguring() ? options_.fastStatusIntervalMs : options_.statusIntervalMs;
    if (statusTimer_.interval() != ms)
        statusTimer_.setInterval(ms);
}

void EngineControl::setMeterActive(bool on)
{
    if (on == meterActive_)
        return;
    meterActive_ = on;
    updateStatusInterval();
    emit meterActiveChanged();
}

// ---------------------------------------------------------------- status values

QString EngineControl::engineState() const
{
    return connected() ? status_.value(QStringLiteral("state")).toString() : QString();
}

QString EngineControl::engineStateText() const
{
    const QString s = engineState();
    if (s == QStringLiteral("processing"))
        return tr("Processing");
    if (s == QStringLiteral("suspended"))
        return tr("Suspended — nothing is playing");
    if (s == QStringLiteral("reconfiguring"))
        return tr("Reconfiguring…");
    if (s == QStringLiteral("not_ready"))
        return tr("Not ready (waiting for the audio graph)");
    if (s == QStringLiteral("engine_failed"))
        return tr("Engine failed");
    if (s == QStringLiteral("stopping"))
        return tr("Stopping");
    return s.isEmpty() ? tr("Unknown") : s;
}

int EngineControl::sampleRate() const
{
    return status_.value(QStringLiteral("sample_rate")).toInt(0);
}

int EngineControl::latencySamples() const
{
    return status_.value(QStringLiteral("latency_samples")).toInt(-1);
}

double EngineControl::latencyMs() const
{
    return status_.value(QStringLiteral("latency_ms")).toDouble(-1);
}

bool EngineControl::reconfiguring() const
{
    return status_.value(QStringLiteral("reconfigure")).toObject().value(QStringLiteral("in_progress")).toBool();
}

double EngineControl::gainReductionDb() const
{
    return status_.value(QStringLiteral("limiter_gain_reduction_db")).toDouble(0.0);
}

QString EngineControl::preset() const
{
    return status_.value(QStringLiteral("preset")).toString();
}

bool EngineControl::presetModified() const
{
    return status_.value(QStringLiteral("preset_modified")).toBool();
}

QString EngineControl::presetText() const
{
    const QString p = preset();
    if (p.isEmpty())
        return {};
    if (presetSource() == QStringLiteral("unsaved")) {
        const QString was = detachedFrom().value(QStringLiteral("name")).toString();
        if (!was.isEmpty() && detachedFrom().value(QStringLiteral("reason")).toString() == QStringLiteral("replaced"))
            return tr("Unsaved (was “%1”, replaced elsewhere)").arg(was);
        return was.isEmpty() ? tr("Unsaved configuration") : tr("Unsaved (was “%1”)").arg(was);
    }
    // Factory presets keep their M16 text (the factory name).
    return presetModified() ? tr("%1 (modified)").arg(p) : p;
}

QString EngineControl::presetSource() const
{
    // Engines before M17 report factory presets only.
    return status_.value(QStringLiteral("preset_source")).toString(preset().isEmpty() ? QString() : QStringLiteral("factory"));
}

QString EngineControl::presetId() const
{
    return status_.value(QStringLiteral("preset_id")).toString();
}

int EngineControl::presetRevision() const
{
    return status_.value(QStringLiteral("preset_revision")).toInt(0);
}

QVariantMap EngineControl::detachedFrom() const
{
    return status_.value(QStringLiteral("detached_from")).toObject().toVariantMap();
}

QVariantMap EngineControl::startupReport() const
{
    return status_.value(QStringLiteral("startup")).toObject().toVariantMap();
}

bool EngineControl::presetsSupported() const
{
    const QJsonObject caps = control_->hello().value(QStringLiteral("capabilities")).toObject();
    return caps.value(QStringLiteral("load_config")).toBool() && caps.value(QStringLiteral("detach_preset")).toBool();
}

// ---------------------------------------------------------------- user presets (M17)

namespace {

QVariantMap fail(const QString& code, const QString& message)
{
    return {{QStringLiteral("ok"), false}, {QStringLiteral("code"), code}, {QStringLiteral("message"), message}};
}

} // namespace

QJsonObject EngineControl::currentValues() const
{
    QJsonObject values;
    for (const QString& id : order_) {
        const Param& p = params_[id];
        if (p.meta.value(QStringLiteral("class")).toString() != QStringLiteral("read_only"))
            values.insert(id, p.engineValue);
    }
    return values;
}

QVariantMap EngineControl::loadCustom(const QString& id)
{
    if (!connected())
        return fail(QStringLiteral("not_connected"), tr("Not connected to the audio engine."));
    if (!presetsSupported())
        return fail(QStringLiteral("unsupported"), tr("This engine cannot load saved presets (update CiAYN)."));
    if (presets_ == nullptr)
        return fail(QStringLiteral("unavailable"), tr("No preset directory."));
    const QVariantMap r = presets_->read(id);
    if (!r.value(QStringLiteral("ok")).toBool()) {
        setNotice(tr("Preset not loaded: %1").arg(r.value(QStringLiteral("message")).toString()), true);
        return r;
    }
    Mutation m;
    m.kind = Kind::Config;
    m.preset = r.value(QStringLiteral("name")).toString();
    m.values = QJsonObject::fromVariantMap(r.value(QStringLiteral("parameters")).toMap());
    m.label = QJsonObject{{QStringLiteral("source"), QStringLiteral("custom")},
                          {QStringLiteral("id"), r.value(QStringLiteral("id")).toString()},
                          {QStringLiteral("name"), m.preset},
                          {QStringLiteral("revision"), r.value(QStringLiteral("revision")).toLongLong()}};
    priority_.append(m);
    setNotice(tr("Loading preset %1…").arg(m.preset), false);
    pump();
    return {{QStringLiteral("ok"), true}};
}

QVariantMap EngineControl::saveAs(const QString& name, const QString& description)
{
    if (!connected())
        return fail(QStringLiteral("not_connected"), tr("Not connected to the audio engine."));
    if (!presetsSupported())
        return fail(QStringLiteral("unsupported"), tr("This engine cannot adopt saved presets (update CiAYN)."));
    if (presets_ == nullptr)
        return fail(QStringLiteral("unavailable"), tr("No preset directory."));
    if (!settled())
        return fail(QStringLiteral("busy"), tr("A change is still being applied; save when it has finished."));
    const QJsonObject values = currentValues();
    QString source;
    if (presetSource() == QStringLiteral("factory"))
        source = preset();
    else if (presetSource() == QStringLiteral("custom"))
        source = QStringLiteral("custom:") + presetId();
    const QVariantMap r = presets_->createPreset(name, description, values.toVariantMap(), source, sampleRate());
    if (!r.value(QStringLiteral("ok")).toBool())
        return r;
    const QJsonObject label{{QStringLiteral("source"), QStringLiteral("custom")},
                            {QStringLiteral("id"), r.value(QStringLiteral("id")).toString()},
                            {QStringLiteral("name"), r.value(QStringLiteral("name")).toString()},
                            {QStringLiteral("revision"), r.value(QStringLiteral("revision")).toLongLong()}};
    adopt(label, &values, r.value(QStringLiteral("name")).toString());
    return r;
}

QVariantMap EngineControl::updateActive()
{
    if (!connected())
        return fail(QStringLiteral("not_connected"), tr("Not connected to the audio engine."));
    if (presets_ == nullptr || presetSource() != QStringLiteral("custom"))
        return fail(QStringLiteral("invalid_value"), tr("The running configuration is not a saved preset."));
    if (!settled())
        return fail(QStringLiteral("busy"), tr("A change is still being applied; update when it has finished."));
    const QJsonObject values = currentValues();
    const QVariantMap r = presets_->updatePreset(presetId(), presetRevision(), values.toVariantMap());
    if (!r.value(QStringLiteral("ok")).toBool())
        return r;
    const QJsonObject label{{QStringLiteral("source"), QStringLiteral("custom")},
                            {QStringLiteral("id"), r.value(QStringLiteral("id")).toString()},
                            {QStringLiteral("name"), r.value(QStringLiteral("name")).toString()},
                            {QStringLiteral("revision"), r.value(QStringLiteral("revision")).toLongLong()}};
    adopt(label, &values, r.value(QStringLiteral("name")).toString());
    return r;
}

QVariantMap EngineControl::renamePreset(const QString& id, int revision, const QString& name)
{
    if (presets_ == nullptr)
        return fail(QStringLiteral("unavailable"), tr("No preset directory."));
    const QVariantMap r = presets_->renamePreset(id, revision, name);
    if (r.value(QStringLiteral("ok")).toBool() && connected() && presetSource() == QStringLiteral("custom")
        && presetId() == id) {
        const QJsonObject label{{QStringLiteral("source"), QStringLiteral("custom")},
                                {QStringLiteral("id"), id},
                                {QStringLiteral("name"), r.value(QStringLiteral("name")).toString()},
                                {QStringLiteral("revision"), r.value(QStringLiteral("revision")).toLongLong()}};
        adopt(label, nullptr, r.value(QStringLiteral("name")).toString());
    }
    return r;
}

QVariantMap EngineControl::deletePreset(const QString& id, int revision, const QString& startupReplacement)
{
    if (presets_ == nullptr)
        return fail(QStringLiteral("unavailable"), tr("No preset directory."));
    const QString name = presets_->preset(id).value(QStringLiteral("title")).toString();
    const QVariantMap r = presets_->removePreset(id, revision, startupReplacement);
    if (!r.value(QStringLiteral("ok")).toBool()) {
        setNotice(tr("“%1” was not deleted: %2").arg(name, r.value(QStringLiteral("message")).toString()), true);
        return r;
    }
    QString text = tr("Deleted “%1”.").arg(name);
    if (r.value(QStringLiteral("startupChanged")).toBool())
        text += tr(" Startup preset: %1.").arg(presets_->displayName(r.value(QStringLiteral("startup")).toString()));
    if (connected() && presetSource() == QStringLiteral("custom") && presetId() == id) {
        text += tr(" The running sound is kept as an unsaved configuration.");
        detach(id);
    }
    setNotice(text, false);
    return r;
}

void EngineControl::adopt(const QJsonObject& label, const QJsonObject* parameters, const QString& name)
{
    QJsonObject args{{QStringLiteral("label"), label}};
    if (parameters != nullptr)
        args.insert(QStringLiteral("parameters"), *parameters);
    const QString inst = control_->instanceId();
    const quint64 id = control_->request(QStringLiteral("adopt_preset"), args, [this, name, inst](const RuntimeResponse& r) {
        emit mutationAnswered(QStringLiteral("adopt_preset"), r.ok);
        if (r.transportFailure) {
            setNotice(tr("Saved “%1”; whether the engine took it as its active preset is unknown "
                         "(connection lost).").arg(name), true);
        } else if (!r.ok && r.code == QStringLiteral("conflict")) {
            setNotice(tr("Saved “%1”; the engine's values changed meanwhile, so it is shown as modified.").arg(name),
                      false);
        } else if (!r.ok) {
            setNotice(tr("Saved “%1”; the engine refused it as its active preset: %2").arg(name, r.message), true);
        } else {
            setNotice(tr("Saved “%1”; it is now the active preset.").arg(name), false);
        }
        if (inst == instance_)
            pollStatus();
    });
    if (id == 0)
        setNotice(tr("Saved “%1”; the engine could not be told (not connected).").arg(name), true);
}

void EngineControl::detach(const QString& id)
{
    detachPending_ = id;
    if (!connected())
        return;
    const quint64 rid = control_->request(QStringLiteral("detach_preset"), QJsonObject{{QStringLiteral("preset_id"), id}},
                                          [this, id](const RuntimeResponse& r) {
        emit mutationAnswered(QStringLiteral("detach_preset"), r.ok);
        if (r.transportFailure)
            return;   // resent after reconnecting (idempotent)
        if (detachPending_ == id)
            detachPending_.clear();
        if (!r.ok && r.code != QStringLiteral("conflict"))
            setNotice(tr("The engine kept the deleted preset's name: %1").arg(r.message), true);
        pollStatus();
    });
    Q_UNUSED(rid);
}

void EngineControl::checkActivePresetExists()
{
    // A preset deleted while the GUI was away (or by the CLI): the engine
    // must not keep presenting it as saved.
    if (presets_ == nullptr || !presets_->available() || !presets_->error().isEmpty() || !connected()
        || presetSource() != QStringLiteral("custom"))
        return;
    const QString id = presetId();
    if (id.isEmpty() || id == detachChecked_ || presets_->exists(id))
        return;
    detachChecked_ = id;
    detach(id);
}

bool EngineControl::eqLive() const
{
    return control_->hello().value(QStringLiteral("capabilities")).toObject().value(QStringLiteral("eq_live")).toBool(true);
}

bool EngineControl::settled() const
{
    return !inFlight_ && liveQueue_.isEmpty() && eqQueue_.isEmpty() && priority_.isEmpty() && tickets_.isEmpty();
}

// ---------------------------------------------------------------- helpers

bool EngineControl::isReconfigure(const Param& p) const
{
    if (p.meta.value(QStringLiteral("class")).toString() == QStringLiteral("reconfigure"))
        return true;
    // Without a live EQ (no design worker), equalizer design parameters
    // need a reconfiguration too.
    return !eqLive() && p.meta.value(QStringLiteral("group")).toString() == QStringLiteral("equalizer.design");
}

bool EngineControl::isEq(const QString& id) const
{
    const auto it = params_.constFind(id);
    return it != params_.constEnd()
           && it->meta.value(QStringLiteral("group")).toString() == QStringLiteral("equalizer.design");
}

QString EngineControl::ticketKey(const QString& instance, quint64 id) const
{
    return instance + QLatin1Char('/') + QString::number(id);
}

void EngineControl::setUi(const QString& id, Ui ui, const QString& message)
{
    auto it = params_.find(id);
    if (it == params_.end())
        return;
    if (it->ui == ui && it->message == message)
        return;
    it->ui = ui;
    it->message = message;
    emit paramStateChanged(id, uiName(ui), message);
}

void EngineControl::setNotice(const QString& text, bool error)
{
    if (text == notice_ && error == noticeIsError_)
        return;
    notice_ = text;
    noticeIsError_ = error;
    emit noticeChanged();
}

void EngineControl::bump()
{
    ++revision_;
    emit parametersChanged();
}

void EngineControl::publishLiveState()
{
    if (controller_ == nullptr)
        return;
    if (!connected()) {
        if (!lastPublished_.isEmpty()) {
            lastPublished_.clear();
            controller_->setLiveState({}, {});
        }
        return;
    }
    if (!settled() || preset().isEmpty())
        return;
    // The preset key the controller describes: a factory name,
    // "custom:<id>" or "unsaved" (M17).
    const QString key0 = presetSource() == QStringLiteral("custom")    ? QStringLiteral("custom:") + presetId()
                         : presetSource() == QStringLiteral("unsaved") ? QStringLiteral("unsaved")
                                                                       : preset();
    QJsonObject values;
    for (const QString& id : order_)
        values.insert(id, params_.value(id).engineValue);
    const QString json = QString::fromUtf8(QJsonDocument(values).toJson(QJsonDocument::Compact));
    const QString key = key0 + QLatin1Char('|') + json;
    if (key == lastPublished_)
        return;
    lastPublished_ = key;
    controller_->setLiveState(key0, json);
}

EngineControl::Ui EngineControl::uiState(const QString& id) const
{
    return params_.value(id).ui;
}

QString EngineControl::uiName(Ui ui)
{
    switch (ui) {
    case Ui::Idle:       return QStringLiteral("idle");
    case Ui::Staged:     return QStringLiteral("staged");
    case Ui::Invalid:    return QStringLiteral("invalid");
    case Ui::Queued:     return QStringLiteral("queued");
    case Ui::Waiting:    return QStringLiteral("waiting");
    case Ui::Sending:    return QStringLiteral("sending");
    case Ui::Pending:    return QStringLiteral("pending");
    case Ui::Applied:    return QStringLiteral("applied");
    case Ui::Superseded: return QStringLiteral("superseded");
    case Ui::Rejected:   return QStringLiteral("rejected");
    case Ui::Cancelled:  return QStringLiteral("cancelled");
    case Ui::Unknown:    return QStringLiteral("unknown");
    case Ui::Uncertain:  return QStringLiteral("uncertain");
    case Ui::Restarted:  return QStringLiteral("restarted");
    }
    return {};
}

QList<quint64> EngineControl::trackedTickets() const
{
    QList<quint64> out;
    for (auto it = tickets_.begin(); it != tickets_.end(); ++it)
        out << it.key().section(QLatin1Char('/'), 1).toULongLong();
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace ciayn::gui
