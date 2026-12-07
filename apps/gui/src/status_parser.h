// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Parsing of `ciayn-routing status --json` (pure; unit-tested).

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantMap>

namespace ciayn::gui {

struct OutputDevice {
    int id{-1};
    QString name;
    QString description;
    bool isDefault{false};

    QVariantMap toVariant() const;
};

struct RoutingStatus {
    bool valid{false};          // JSON parsed and has the expected shape
    QString parseError;

    bool pipewireAvailable{false};
    QString pipewireError;

    bool running{false};        // CiAYN smart filter nodes present
    bool bypassed{false};       // WirePlumber routing bypass active
    bool healthy{true};
    QStringList issues;
    QStringList recovery;       // commands to recover from CiAYN-as-default
    QStringList streamsIntoCiayn;
    QStringList outputTo;

    QString runningPreset;      // empty when not running or unknown
    QString defaultSink;
    bool hasCurrentOutput{false};
    OutputDevice currentOutput;
    QList<OutputDevice> outputs;

    int sampleRate{0};          // 0 = unknown
    QString sampleRateSource;   // "ciayn-output-format" or "graph-clock"
    int graphQuantum{0};
    int latencySamples{-1};     // -1 = not reported

    QString transientState;     // systemd ActiveState of the temporary unit
    QString serviceState;       // systemd ActiveState of the installed unit
    bool installed{false};

    // The running engine's runtime control socket (M15/M16); empty when
    // routing is off or the engine has no control socket.
    QString controlSocket;

    // M19 fail-closed routing. hasSafety: the helper reports "safety"
    // (older helpers do not; the M14 fields above are then used alone).
    // safety: off | arming | starting | ready-idle | processing | bypassed |
    // failed | guard-lost | stopping | unavailable. Only "processing" means processed
    // audio reaches the output; every state but off / bypassed is muted.
    bool hasSafety{false};
    QString safety;
    QString failureStep;        // failed / guard-lost: E0-E4, engine, gate, guard, ...
    QString failureDetail;
    QString routingMode;        // "session", "persistent" or empty (off)
    bool guardInstalled{false};
    bool guardCurrent{false};
    QStringList heldStreams;    // "stream → target": held silent (explicit other output)
};

RoutingStatus parseStatus(const QByteArray& json);

} // namespace ciayn::gui
