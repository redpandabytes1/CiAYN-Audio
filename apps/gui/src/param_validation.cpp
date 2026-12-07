// SPDX-License-Identifier: GPL-3.0-or-later
#include "param_validation.h"

#include <QJsonArray>
#include <QObject>
#include <QStringList>

#include <cmath>

namespace ciayn::gui {

namespace {

QString fmt(double v)
{
    return QString::number(v, 'g', 6);
}

Validation fail(const QString& message)
{
    return Validation{false, true, message};
}

// Members of a get_parameters entry that carry no constraint (display /
// state) or that validateValue evaluates.
const QStringList& knownMembers()
{
    static const QStringList k{
        QStringLiteral("id"), QStringLiteral("type"), QStringLiteral("unit"), QStringLiteral("min"),
        QStringLiteral("max"), QStringLiteral("step"), QStringLiteral("parity"),
        QStringLiteral("max_exclusive_rate_fraction"), QStringLiteral("max_bands"), QStringLiteral("band"),
        QStringLiteral("max_combined_gain_db"), QStringLiteral("default"), QStringLiteral("class"),
        QStringLiteral("ramp_ms"), QStringLiteral("group"), QStringLiteral("description"),
        QStringLiteral("value"), QStringLiteral("state"), QStringLiteral("off_value")};
    return k;
}

// Checks one band field against {min, max, min_exclusive, max_exclusive}.
// max_exclusive may be "nyquist" (half the sample rate).
Validation checkField(const QJsonObject& range, const QString& name, const QJsonValue& v, int sampleRate)
{
    if (!v.isDouble() || !std::isfinite(v.toDouble()))
        return fail(QObject::tr("%1 must be a finite number").arg(name));
    const double x = v.toDouble();
    for (auto it = range.begin(); it != range.end(); ++it) {
        const QString key = it.key();
        if (key == QStringLiteral("min") && x < it.value().toDouble())
            return fail(QObject::tr("%1 must be at least %2").arg(name, fmt(it.value().toDouble())));
        if (key == QStringLiteral("max") && x > it.value().toDouble())
            return fail(QObject::tr("%1 must be at most %2").arg(name, fmt(it.value().toDouble())));
        if (key == QStringLiteral("min_exclusive") && !(x > it.value().toDouble()))
            return fail(QObject::tr("%1 must be above %2").arg(name, fmt(it.value().toDouble())));
        if (key == QStringLiteral("max_exclusive")) {
            if (it.value().isString() && it.value().toString() == QStringLiteral("nyquist")) {
                if (sampleRate > 0 && !(x < 0.5 * sampleRate))
                    return fail(QObject::tr("%1 must be below Nyquist (%2 Hz)").arg(name, fmt(0.5 * sampleRate)));
            } else if (it.value().isDouble()) {
                if (!(x < it.value().toDouble()))
                    return fail(QObject::tr("%1 must be below %2").arg(name, fmt(it.value().toDouble())));
            } else {
                return Validation{true, false, {}};
            }
        } else if (key != QStringLiteral("min") && key != QStringLiteral("max")
                   && key != QStringLiteral("min_exclusive")) {
            return Validation{true, false, {}};   // unknown field constraint
        }
    }
    return {};
}

} // namespace

bool metadataUnderstood(const QJsonObject& meta)
{
    for (auto it = meta.begin(); it != meta.end(); ++it)
        if (!knownMembers().contains(it.key()))
            return false;
    const QString parity = meta.value(QStringLiteral("parity")).toString();
    if (meta.contains(QStringLiteral("parity")) && parity != QStringLiteral("odd")
        && parity != QStringLiteral("even"))
        return false;
    const QString type = meta.value(QStringLiteral("type")).toString();
    if (meta.contains(QStringLiteral("off_value")) && !meta.value(QStringLiteral("off_value")).isDouble())
        return false;
    return type == QStringLiteral("number") || type == QStringLiteral("integer")
           || type == QStringLiteral("bands") || type == QStringLiteral("boolean");
}

Validation validateValue(const QJsonObject& meta, const QJsonValue& value, int sampleRate)
{
    if (!metadataUnderstood(meta))
        return Validation{true, false, {}};
    const QString type = meta.value(QStringLiteral("type")).toString();
    const QString id = meta.value(QStringLiteral("id")).toString();

    if (type == QStringLiteral("bands")) {
        if (!value.isArray())
            return fail(QObject::tr("%1 must be a list of bands").arg(id));
        const QJsonArray bands = value.toArray();
        const double maxBands = meta.value(QStringLiteral("max_bands")).toDouble(-1);
        if (maxBands >= 0 && static_cast<double>(bands.size()) > maxBands)
            return fail(QObject::tr("at most %1 bands").arg(fmt(maxBands)));
        const QJsonObject band = meta.value(QStringLiteral("band")).toObject();
        bool checked = true;
        for (qsizetype i = 0; i < bands.size(); ++i) {
            const QJsonObject b = bands.at(i).toObject();
            if (!bands.at(i).isObject() || b.size() != 3)
                return fail(QObject::tr("band %1: frequency_hz, gain_db and bandwidth_octaves are required")
                                .arg(i + 1));
            for (const QString& f : {QStringLiteral("frequency_hz"), QStringLiteral("gain_db"),
                                     QStringLiteral("bandwidth_octaves")}) {
                if (!b.contains(f))
                    return fail(QObject::tr("band %1: %2 is required").arg(i + 1).arg(f));
                const Validation r = checkField(band.value(f).toObject(),
                                                QObject::tr("band %1 %2").arg(i + 1).arg(f), b.value(f), sampleRate);
                if (!r.ok)
                    return r;
                checked = checked && r.checked;
            }
        }
        return Validation{true, checked, {}};
    }

    if (type == QStringLiteral("boolean")) {
        if (!value.isBool())
            return fail(QObject::tr("%1 must be on or off").arg(id));
        return {};
    }

    if (!value.isDouble() || !std::isfinite(value.toDouble()))
        return fail(QObject::tr("%1 must be a finite number").arg(id));
    const double x = value.toDouble();
    // v1.1: an "off" value outside the range (e.g. a filter cutoff of 0).
    if (meta.contains(QStringLiteral("off_value")) && x == meta.value(QStringLiteral("off_value")).toDouble())
        return {};
    const double lo = meta.value(QStringLiteral("min")).toDouble();
    const double hi = meta.value(QStringLiteral("max")).toDouble();
    if (x < lo || x > hi)
        return fail(QObject::tr("%1 must be in [%2, %3]").arg(id, fmt(lo), fmt(hi)));
    if (type == QStringLiteral("integer") && x != std::floor(x))
        return fail(QObject::tr("%1 must be an integer").arg(id));
    const double step = meta.value(QStringLiteral("step")).toDouble(0.0);
    if (step > 0.0) {
        const double k = (x - lo) / step;
        if (std::fabs(k - std::round(k)) > 1e-9)
            return fail(QObject::tr("%1 must be %2 plus a multiple of %3").arg(id, fmt(lo), fmt(step)));
    }
    const QString parity = meta.value(QStringLiteral("parity")).toString();
    if (parity == QStringLiteral("odd") && std::fmod(std::fabs(x), 2.0) != 1.0)
        return fail(QObject::tr("%1 must be odd").arg(id));
    if (parity == QStringLiteral("even") && std::fmod(std::fabs(x), 2.0) == 1.0)
        return fail(QObject::tr("%1 must be even").arg(id));
    const double fraction = meta.value(QStringLiteral("max_exclusive_rate_fraction")).toDouble(0.0);
    if (fraction > 0.0 && sampleRate > 0 && !(x < fraction * sampleRate))
        return fail(QObject::tr("%1 must be below %2 at %3 Hz").arg(id, fmt(fraction * sampleRate)).arg(sampleRate));
    return {};
}

} // namespace ciayn::gui
