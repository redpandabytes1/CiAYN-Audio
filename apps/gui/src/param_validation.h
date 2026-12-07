// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Client-side parameter validation from the engine's get_parameters
// metadata only (Milestone 16). Pure and unit-tested.
//
// Used to give immediate feedback and to avoid pointless requests. It never
// clamps, and the engine's own validation stays authoritative: a value the
// local check accepts may still be refused by the engine (for example the
// cross-band combined EQ gain limit or the reverb memory limit), and that
// error is shown as the engine reports it. Description texts are never
// parsed: only type (number, integer, bands, boolean), min, max, step,
// parity, max_exclusive_rate_fraction, off_value, max_bands and the band
// field ranges are used. Metadata this code does not
// understand disables the local check for that parameter (the engine
// decides) instead of guessing.

#include <QJsonObject>
#include <QJsonValue>
#include <QString>

namespace ciayn::gui {

struct Validation {
    bool ok{true};
    bool checked{true};   // false: unknown metadata, left to the engine
    QString message;
};

// meta: one get_parameters entry. sampleRate: the engine's prepared rate
// (0 = unknown: rate-dependent limits are then left to the engine).
Validation validateValue(const QJsonObject& meta, const QJsonValue& value, int sampleRate);

// True if every member of the metadata entry is understood by
// validateValue (unknown members disable local checking).
bool metadataUnderstood(const QJsonObject& meta);

} // namespace ciayn::gui
