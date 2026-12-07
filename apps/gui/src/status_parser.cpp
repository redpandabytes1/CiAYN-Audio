// SPDX-License-Identifier: GPL-3.0-or-later
#include "status_parser.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

namespace ciayn::gui {

namespace {

QStringList strings(const QJsonValue& v)
{
    QStringList out;
    for (const QJsonValue& item : v.toArray())
        if (item.isString())
            out << item.toString();
    return out;
}

OutputDevice device(const QJsonObject& o)
{
    OutputDevice d;
    d.id = o.value(QStringLiteral("id")).toInt(-1);
    d.name = o.value(QStringLiteral("name")).toString();
    d.description = o.value(QStringLiteral("description")).toString(d.name);
    d.isDefault = o.value(QStringLiteral("is_default")).toBool();
    return d;
}

int intOr(const QJsonObject& o, const char* key, int fallback)
{
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isDouble() ? v.toInt(fallback) : fallback;
}

} // namespace

QVariantMap OutputDevice::toVariant() const
{
    return {{QStringLiteral("id"), id},
            {QStringLiteral("name"), name},
            {QStringLiteral("description"), description},
            {QStringLiteral("isDefault"), isDefault}};
}

RoutingStatus parseStatus(const QByteArray& json)
{
    RoutingStatus s;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        s.parseError = err.error != QJsonParseError::NoError
                           ? QStringLiteral("invalid status JSON: %1").arg(err.errorString())
                           : QStringLiteral("status JSON is not an object");
        return s;
    }
    const QJsonObject o = doc.object();
    if (!o.contains(QStringLiteral("running"))) {
        s.parseError = QStringLiteral("status JSON lacks the 'running' field");
        return s;
    }
    s.valid = true;
    // Older helpers have no "pipewire" field; a successful report implies it.
    const QString pw = o.value(QStringLiteral("pipewire")).toString(QStringLiteral("connected"));
    s.pipewireAvailable = pw == QStringLiteral("connected");
    s.pipewireError = o.value(QStringLiteral("error")).toString();

    s.running = o.value(QStringLiteral("running")).toBool();
    s.bypassed = o.value(QStringLiteral("bypassed")).toBool();
    s.healthy = o.value(QStringLiteral("healthy")).toBool(true);
    s.issues = strings(o.value(QStringLiteral("issues")));
    s.recovery = strings(o.value(QStringLiteral("recovery")));
    s.streamsIntoCiayn = strings(o.value(QStringLiteral("streams_into_ciayn")));
    s.outputTo = strings(o.value(QStringLiteral("ciayn_output_to")));
    s.runningPreset = s.running ? o.value(QStringLiteral("running_preset")).toString() : QString();
    s.defaultSink = o.value(QStringLiteral("default_sink")).toString();
    s.controlSocket = s.running ? o.value(QStringLiteral("control_socket")).toString() : QString();

    const QJsonValue current = o.value(QStringLiteral("current_output"));
    if (current.isObject()) {
        s.hasCurrentOutput = true;
        s.currentOutput = device(current.toObject());
    }
    for (const QJsonValue& v : o.value(QStringLiteral("outputs")).toArray())
        if (v.isObject())
            s.outputs << device(v.toObject());

    s.sampleRate = intOr(o, "sample_rate", 0);
    s.sampleRateSource = o.value(QStringLiteral("sample_rate_source")).toString();
    s.graphQuantum = intOr(o, "graph_quantum", 0);
    s.latencySamples = s.running ? intOr(o, "latency_samples", -1) : -1;

    s.transientState = o.value(QStringLiteral("transient")).toString();
    s.serviceState = o.value(QStringLiteral("service")).toObject()
                         .value(QStringLiteral("ActiveState")).toString();
    s.installed = o.value(QStringLiteral("installed")).toBool();

    const QJsonValue safety = o.value(QStringLiteral("safety"));
    if (safety.isString()) {
        s.hasSafety = true;
        s.safety = safety.toString();
        const QJsonObject f = o.value(QStringLiteral("failure")).toObject();
        s.failureStep = f.value(QStringLiteral("step")).toString();
        s.failureDetail = f.value(QStringLiteral("detail")).toString();
        s.routingMode = o.value(QStringLiteral("routing_mode")).toString();
        const QJsonObject g = o.value(QStringLiteral("guard")).toObject();
        s.guardInstalled = g.value(QStringLiteral("installed")).toBool();
        s.guardCurrent = g.value(QStringLiteral("version_ok")).toBool();
        for (const QJsonValue& v : o.value(QStringLiteral("held_streams")).toArray()) {
            const QJsonObject h = v.toObject();
            const QString stream = h.value(QStringLiteral("stream")).toString();
            if (!stream.isEmpty())
                s.heldStreams << QStringLiteral("%1 → %2").arg(stream, h.value(QStringLiteral("target")).toString());
        }
    }
    return s;
}

} // namespace ciayn::gui
