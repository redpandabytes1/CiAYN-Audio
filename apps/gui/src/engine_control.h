// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// EngineControl - the GUI's live connection to the running ciayn-audio
// engine (Milestone 16, QML singleton). Speaks runtime control protocol v1
// over two RuntimeClient connections:
//
//   control  set_parameters / load_preset (and an idle keepalive)
//   monitor  get_status, get_parameters, get_ticket
//
// so status, metering and ticket polls never wait behind a mutation, which
// the engine may hold for up to its response_wait (250 ms).
//
// Values: every parameter's metadata and value come from get_parameters
// (nothing about ranges, classes or defaults is hard-coded). A control
// shows the engine's value, except while the user's own change of that
// parameter is being edited / queued / sent / pending; nothing is shown as
// applied before the engine says so (ticket state).
//
// Sending: live changes are coalesced (latest value wins per parameter),
// equalizer parameters are always sent alone, at most one mutation is in
// flight, and reconfiguration-class changes (and presets that need one) are
// sent only after an explicit confirmation, with allow_reconfigure.
//
// Engine identity: tickets are keyed by the engine's instance_id. After a
// reconnect to the same process, open tickets are recovered with
// get_ticket; after a reconnect to a different process (a restart), they
// are discarded, never queried, nothing queued is replayed, and the values
// are re-read. A mutation whose response was lost with the connection has
// an unknown outcome: it is never resent and no ticket is invented; the
// parameters show "Outcome unknown" and the engine's actual values.

#include "runtime_client.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

#include <optional>
#include <utility>

class QQmlEngine;
class QJSEngine;

namespace ciayn::gui {

class CiaynController;
class PresetManager;

class EngineControl final : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(Connection connection READ connection NOTIFY connectionChanged)
    Q_PROPERTY(QString connectionText READ connectionText NOTIFY connectionChanged)
    Q_PROPERTY(bool connected READ connected NOTIFY connectionChanged)
    Q_PROPERTY(bool available READ available NOTIFY connectionChanged)
    Q_PROPERTY(QString socketPath READ socketPath NOTIFY connectionChanged)

    Q_PROPERTY(QVariantMap status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString engineState READ engineState NOTIFY statusChanged)
    Q_PROPERTY(QString engineStateText READ engineStateText NOTIFY statusChanged)
    Q_PROPERTY(int sampleRate READ sampleRate NOTIFY statusChanged)
    Q_PROPERTY(int latencySamples READ latencySamples NOTIFY statusChanged)
    Q_PROPERTY(double latencyMs READ latencyMs NOTIFY statusChanged)
    Q_PROPERTY(bool reconfiguring READ reconfiguring NOTIFY statusChanged)
    Q_PROPERTY(double gainReductionDb READ gainReductionDb NOTIFY statusChanged)
    Q_PROPERTY(QString preset READ preset NOTIFY statusChanged)
    Q_PROPERTY(bool presetModified READ presetModified NOTIFY statusChanged)
    Q_PROPERTY(QString presetText READ presetText NOTIFY statusChanged)
    // M17: the engine's preset identity ("factory" | "custom" | "unsaved").
    Q_PROPERTY(QString presetSource READ presetSource NOTIFY statusChanged)
    Q_PROPERTY(QString presetId READ presetId NOTIFY statusChanged)
    Q_PROPERTY(int presetRevision READ presetRevision NOTIFY statusChanged)
    Q_PROPERTY(QVariantMap detachedFrom READ detachedFrom NOTIFY statusChanged)
    Q_PROPERTY(QVariantMap startupReport READ startupReport NOTIFY statusChanged)
    // The engine accepts load_config / adopt_preset / detach_preset.
    Q_PROPERTY(bool presetsSupported READ presetsSupported NOTIFY connectionChanged)
    Q_PROPERTY(bool eqLive READ eqLive NOTIFY connectionChanged)
    Q_PROPERTY(QString instanceId READ instanceId NOTIFY connectionChanged)

    Q_PROPERTY(int revision READ revision NOTIFY parametersChanged)
    Q_PROPERTY(QStringList parameterIds READ parameterIds NOTIFY parametersChanged)
    Q_PROPERTY(bool settled READ settled NOTIFY parametersChanged)

    Q_PROPERTY(bool meterActive READ meterActive WRITE setMeterActive NOTIFY meterActiveChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
    Q_PROPERTY(bool noticeIsError READ noticeIsError NOTIFY noticeChanged)
    Q_PROPERTY(QVariantMap confirmation READ confirmation NOTIFY confirmationChanged)

public:
    enum Connection { Unavailable, Disconnected, Connecting, Connected, Unsupported };
    Q_ENUM(Connection)

    // Per-parameter UI state.
    enum class Ui {
        Idle,
        Staged,       // a reconfiguration-class value awaiting Apply
        Invalid,      // refused locally (metadata), nothing sent
        Queued,
        Waiting,      // engine busy / reconfiguring: retried
        Sending,
        Pending,      // ticket pending
        Applied,
        Superseded,   // changed by another client
        Rejected,
        Cancelled,
        Unknown,      // connection lost with a known pending ticket
        Uncertain,    // response lost: outcome unknown
        Restarted,    // the engine restarted: old tickets discarded
    };

    struct Options {
        int statusIntervalMs{1000};
        int fastStatusIntervalMs{100};
        int ticketPollMs{100};
        int suspendedTicketPollMs{1000};
        int sendHoldMs{30};
        int eqThrottleMs{120};
        int retryMs{200};
        int keepaliveMs{30000};
        RuntimeClient::Options client{};
    };

    // Deliberately not default-constructible: QML would then construct its
    // own singleton instead of using create() (the application's instance).
    explicit EngineControl(Options options, QObject* parent = nullptr);
    ~EngineControl() override;

    static EngineControl* create(QQmlEngine*, QJSEngine*);
    static void setInstance(EngineControl* instance);
    static EngineControl* instance();

    // Routing integration (optional): socket path discovery, live preset,
    // preset-info with the values in effect.
    void attachController(CiaynController* controller);
    // A fixed socket path (--control-socket / $CIAYN_CONTROL_SOCKET):
    // overrides the one reported by ciayn-routing.
    void setSocketOverride(const QString& path);
    void setSocketPath(const QString& path);
    // User presets (M17), optional.
    void setPresetManager(PresetManager* manager);

    Connection connection() const noexcept { return connection_; }
    QString connectionText() const;
    bool connected() const noexcept { return connection_ == Connected && registryLoaded_; }
    bool available() const noexcept { return !socketPath_.isEmpty(); }
    QString socketPath() const { return socketPath_; }

    QVariantMap status() const { return status_.toVariantMap(); }
    QString engineState() const;
    QString engineStateText() const;
    int sampleRate() const;
    int latencySamples() const;
    double latencyMs() const;
    bool reconfiguring() const;
    double gainReductionDb() const;
    QString preset() const;
    bool presetModified() const;
    QString presetText() const;
    QString presetSource() const;
    QString presetId() const;
    int presetRevision() const;
    QVariantMap detachedFrom() const;
    QVariantMap startupReport() const;
    bool presetsSupported() const;
    bool eqLive() const;
    QString instanceId() const { return instance_; }

    int revision() const noexcept { return revision_; }
    QStringList parameterIds() const { return order_; }
    // Nothing queued, in flight or pending: the engine's values are settled.
    bool settled() const;

    bool meterActive() const noexcept { return meterActive_; }
    void setMeterActive(bool on);
    QString notice() const { return notice_; }
    bool noticeIsError() const noexcept { return noticeIsError_; }
    QVariantMap confirmation() const { return confirmation_; }

    // ---- QML API

    // One parameter: its get_parameters metadata, plus
    //   value         the value to display (see above)
    //   engineValue   the engine's configured value
    //   engineState   "pending" / "applied" (get_parameters)
    //   ui            idle, staged, invalid, queued, waiting, sending,
    //                 pending, applied, superseded, rejected, cancelled,
    //                 unknown, uncertain, restarted
    //   message       text for the state marker ("" for idle)
    //   reconfigure   true if changing it needs a reconfiguration
    //   enabled       connected and not reconfiguring
    Q_INVOKABLE QVariantMap param(const QString& id) const;
    // Local check from metadata only; "" if acceptable (the engine decides).
    Q_INVOKABLE QString validate(const QString& id, const QVariant& value) const;
    // A user edit. Live parameters are queued and sent (coalesced; EQ
    // throttled while dragging). Reconfiguration-class parameters are only
    // staged. Returns "" or the local validation message.
    Q_INVOKABLE QString setValue(const QString& id, const QVariant& value, bool dragging = false);
    // The drag of an EQ control ended: send its latest value now.
    Q_INVOKABLE void endDrag(const QString& id);
    // A reconfiguration-class value: ask for confirmation (emits
    // confirmationRequested), or discard the staged value.
    Q_INVOKABLE void applyStaged(const QString& id);
    Q_INVOKABLE void discardStaged(const QString& id);
    // Live preset load (load_preset). Needs a confirmation if the engine
    // answers requires_reconfigure. Returns false if not connected.
    Q_INVOKABLE bool loadPreset(const QString& preset);
    // ---- user presets (M17); each returns {ok, code, message, ...}
    // Loads a saved preset as one complete configuration (load_config),
    // with the same confirmation / ticket / uncertain-outcome rules as
    // loadPreset.
    Q_INVOKABLE QVariantMap loadCustom(const QString& id);
    // Saves the engine's current values (only when settled) as a new preset
    // and makes it the engine's active preset (adopt_preset).
    Q_INVOKABLE QVariantMap saveAs(const QString& name, const QString& description = {});
    // Overwrites the active custom preset with the current values.
    Q_INVOKABLE QVariantMap updateActive();
    // Renames a preset; the engine's name follows if it is the active one.
    Q_INVOKABLE QVariantMap renamePreset(const QString& id, int revision, const QString& name);
    // Deletes a preset (store rules of §4a); if the engine runs it, the
    // running sound is kept as an unsaved configuration (detach_preset).
    Q_INVOKABLE QVariantMap deletePreset(const QString& id, int revision, const QString& startupReplacement);
    Q_INVOKABLE void confirm();
    Q_INVOKABLE void cancelConfirmation();
    // EQ helper: a new band (0 dB, 1 octave) at 1 kHz or the geometric
    // middle of the widest gap between the given bands.
    Q_INVOKABLE QVariantMap suggestBand(const QVariant& bands) const;
    Q_INVOKABLE void clearNotice();
    Q_INVOKABLE void refresh();

    // ---- test access
    RuntimeClient& controlClient() { return *control_; }
    RuntimeClient& monitorClient() { return *monitor_; }
    Ui uiState(const QString& id) const;
    static QString uiName(Ui ui);
    int inFlight() const { return inFlight_ ? 1 : 0; }
    int maxInFlight() const noexcept { return maxInFlight_; }
    QList<quint64> trackedTickets() const;

signals:
    void connectionChanged();
    void statusChanged();
    void parametersChanged();
    void meterActiveChanged();
    void noticeChanged();
    void confirmationChanged();
    void confirmationRequested(const QVariantMap& details);
    // A parameter's UI state changed (tests record the sequence).
    void paramStateChanged(const QString& id, const QString& ui, const QString& message);
    // A mutation response arrived (tests).
    void mutationAnswered(const QString& cmd, bool ok);

private:
    struct Param {
        QJsonObject meta;
        QJsonValue engineValue;
        QString engineState;
        QJsonValue requested;     // the user's value while it is in progress
        Ui ui{Ui::Idle};
        QString message;
        quint64 ticket{0};        // the latest own ticket for this parameter
    };

    enum class Kind { Live, Eq, Reconfigure, Preset, Config };
    static bool wholePreset(Kind k) noexcept { return k == Kind::Preset || k == Kind::Config; }

    struct Mutation {
        Kind kind{Kind::Live};
        QJsonObject values;       // parameter id -> value
        QString preset;           // the preset's display name
        QJsonObject label;        // load_config label
        bool allowReconfigure{false};
        int latencyBefore{-1};    // the engine's latency when it was sent
    };

    struct Ticket {
        QStringList params;
        Kind kind{Kind::Live};
        QString preset;
        int latencyBefore{-1};
        QElapsedTimer lastPoll;
        bool pollOutstanding{false};
    };

    void onClientReady(RuntimeClient* client);
    void onClientLost(RuntimeClient* client, bool hadOutstanding);
    void updateConnection();
    void instanceChanged(const QString& newInstance);

    void pollStatus();
    void updateStatusInterval();
    void requestParameters();
    void onStatus(const QJsonObject& status);
    void onParameters(const QJsonObject& result);
    void pollTickets();
    void onTicket(const QJsonObject& ticket, const QString& instance);

    void pump();
    void send(const Mutation& m);
    void onMutationResponse(const Mutation& m, const RuntimeResponse& r, const QString& instance);
    void markUncertain(const QStringList& ids, bool reconnecting);
    QJsonObject currentValues() const;
    void adopt(const QJsonObject& label, const QJsonObject* parameters, const QString& name);
    void detach(const QString& id);
    void checkActivePresetExists();
    void dropQueued(Ui ui, const QString& message);

    void setUi(const QString& id, Ui ui, const QString& message = {});
    void setNotice(const QString& text, bool error);
    void bump();
    void publishLiveState();
    bool isReconfigure(const Param& p) const;
    bool isEq(const QString& id) const;
    QStringList allIds() const { return order_; }
    QString ticketKey(const QString& instance, quint64 id) const;

    Options options_;
    RuntimeClient* control_;
    RuntimeClient* monitor_;
    CiaynController* controller_{nullptr};
    PresetManager* presets_{nullptr};
    QString detachPending_;      // detach_preset to (re)send: idempotent
    QString detachChecked_;      // the active id already found missing
    QString socketOverride_;
    QString socketPath_;

    Connection connection_{Unavailable};
    QString instance_;          // the accepted engine instance ("" = none)
    bool registryLoaded_{false};
    QJsonObject status_;
    bool statusOutstanding_{false};
    bool statusDue_{false};
    bool paramsOutstanding_{false};
    bool paramsQueued_{false};
    qint64 lastIssued_{-1};
    int ownTicketsSinceStatus_{0};

    QStringList order_;
    QHash<QString, Param> params_;
    int revision_{0};

    QJsonObject liveQueue_;              // coalesced live values
    QMap<QString, QJsonValue> eqQueue_;  // each sent alone
    QList<Mutation> priority_;           // confirmed reconfigure / preset
    std::optional<Mutation> inFlight_;
    int maxInFlight_{0};
    QTimer sendHold_;
    QTimer eqThrottle_;
    QTimer retry_;
    QTimer statusTimer_;
    QTimer ticketTimer_;
    QTimer keepalive_;

    QHash<QString, Ticket> tickets_;     // ticketKey(instance, id)
    QHash<QString, bool> ownTickets_;    // every ticket id we received

    QVariantMap confirmation_;
    std::optional<Mutation> confirmMutation_;
    QString notice_;
    bool noticeIsError_{false};
    bool meterActive_{false};
    bool hadUncertain_{false};
    std::optional<std::pair<int, int>> reconfigureReport_;   // latency before, after
    QString lastPublished_;
};

} // namespace ciayn::gui
