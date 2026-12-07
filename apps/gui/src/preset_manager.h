// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// PresetManager - user presets for the GUI (Milestone 17, QML singleton).
//
// A thin Qt layer over the Qt-free ciayn_presets library (the same code
// the ciayn-presets CLI and the engine's start-up use): the list of
// factory and custom presets, the startup selection, and the operations
// create / update / rename / duplicate / delete / set-startup. Every
// operation is synchronous (milliseconds) and returns a result map
//   {ok, code, message, ...}
// whose message is shown verbatim. A QFileSystemWatcher reloads the list
// when the directory changes (e.g. ciayn-presets used meanwhile).
//
// The GUI never writes preset files itself: PresetStore does (atomic
// writes, revision checks, the deletion order of the startup preset).
//
// M18: export, import, backup, verification, restore preview, restore and
// recovery run on a worker thread (PresetJobs), one at a time, with
// progress, cancellation and a result map delivered through jobFinished().
// While a job runs, `busy` is true and the list is not reloaded.
// Readers wait at most 300 ms for the library lock: a library held by a
// restore keeps the previous list and retries.

#include "preset_jobs.h"

#include <ciayn/presets/preset_store.hpp>

#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <QtQml/qqmlregistration.h>

class QQmlEngine;
class QJSEngine;

namespace ciayn::gui {

class PresetManager final : public QObject {
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON

    Q_PROPERTY(QString directory READ directory NOTIFY changed)
    Q_PROPERTY(bool available READ available NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // Factory presets first (neutral, demo), then custom presets by name:
    //   {kind: "factory"|"custom", id, name, title, description, status,
    //    error, revision, modified, warnings, upgraded, startup, loadable}
    // `id` is the factory name or the custom id.
    Q_PROPERTY(QVariantList presets READ presets NOTIFY changed)
    // "neutral" | "demo" | "custom:<id>"
    Q_PROPERTY(QString startup READ startup NOTIFY changed)
    Q_PROPERTY(QString startupName READ startupName NOTIFY changed)
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    // M18 background jobs.
    Q_PROPERTY(bool busy READ busy NOTIFY jobChanged)
    Q_PROPERTY(QString jobKind READ jobKind NOTIFY jobChanged)
    Q_PROPERTY(double progress READ progress NOTIFY jobChanged)      // 0..1, -1 = unknown
    Q_PROPERTY(QString progressText READ progressText NOTIFY jobChanged)
    Q_PROPERTY(bool canCancel READ canCancel NOTIFY jobChanged)
    Q_PROPERTY(QVariantMap lastResult READ lastResult NOTIFY jobChanged)

public:
    // The library as GUI rows (internal; public for QVariant).
    struct Listing {
        QVariantList rows;
        QString startup{QStringLiteral("neutral")};
        QString error;
        bool busy{false};
    };
    // `dir` empty: PresetStore::default_dir().
    explicit PresetManager(const QString& dir, QObject* parent = nullptr);
    ~PresetManager() override;

    static PresetManager* create(QQmlEngine*, QJSEngine*);
    static void setInstance(PresetManager* instance);
    static PresetManager* instance();

    QString directory() const { return dir_; }
    bool available() const { return !dir_.isEmpty(); }
    QString error() const { return error_; }
    QVariantList presets() const { return rows_; }
    QString startup() const { return startup_; }
    QString startupName() const { return displayName(startup_); }
    int revision() const noexcept { return revision_; }
    bool busy() const noexcept { return jobs_.running(); }
    QString jobKind() const { return jobs_.running() ? jobs_.kind() : QString(); }
    double progress() const noexcept { return progress_; }
    QString progressText() const { return progressText_; }
    bool canCancel() const noexcept { return jobs_.running() && cancellable_; }
    QVariantMap lastResult() const { return lastResult_; }

    Q_INVOKABLE void reload();
    // "" if `name` is acceptable for a new / renamed preset.
    Q_INVOKABLE QString validateName(const QString& name, const QString& exceptId = {}) const;
    // The row of a factory name or custom id ({} if unknown).
    Q_INVOKABLE QVariantMap preset(const QString& id) const;
    Q_INVOKABLE bool exists(const QString& id) const;
    // "Neutral", "Demo", the custom name, or the selection text.
    Q_INVOKABLE QString displayName(const QString& selection) const;
    // Valid startup replacements when deleting `excludingId`.
    Q_INVOKABLE QVariantList startupReplacements(const QString& excludingId) const;

    // `values`: a complete parameter set (get_parameters ids -> values).
    Q_INVOKABLE QVariantMap createPreset(const QString& name, const QString& description, const QVariantMap& values,
                                         const QString& source = {}, int sampleRate = 0);
    Q_INVOKABLE QVariantMap updatePreset(const QString& id, int revision, const QVariantMap& values);
    Q_INVOKABLE QVariantMap renamePreset(const QString& id, int revision, const QString& name);
    Q_INVOKABLE QVariantMap duplicatePreset(const QString& from, const QString& name);
    Q_INVOKABLE QVariantMap removePreset(const QString& id, int revision, const QString& startupReplacement);
    Q_INVOKABLE QVariantMap setStartup(const QString& selection);

    // A custom preset's complete parameter set and metadata
    // ({ok, id, name, revision, parameters: {...}}).
    Q_INVOKABLE QVariantMap read(const QString& id) const;
    QJsonObject parameters(const QString& id, QString* error = nullptr) const;
    // Compact JSON of a custom preset's parameters ("" if unreadable).
    QString parametersJson(const QString& id) const;

    // ---- M18 jobs (background). Each returns false if another job runs;
    // the outcome arrives through jobFinished(kind, result). `file` may be
    // a path or a file: URL.
    Q_INVOKABLE bool exportPreset(const QString& id, const QString& file, bool overwrite);
    // result: {ok, status, action, name, finalName, finalId, origin, exportedBy,
    //          warnings, summary, idConflict, nameConflict, migration, importable,
    //          error, fingerprint, file}
    Q_INVOKABLE bool previewImport(const QString& file, const QString& name, const QString& onConflict);
    Q_INVOKABLE bool importPreset(const QString& file, const QString& name, const QString& onConflict,
                                  const QString& fingerprint);
    Q_INVOKABLE bool createBackup(const QString& file, bool overwrite);
    // result: {ok, verified, error, warnings, entries, excluded, items, omitted,
    //          notManaged, startupBefore, startupAfter, needsSnapshot, exact,
    //          fingerprint, counts, file}
    Q_INVOKABLE bool previewRestore(const QString& file, const QString& mode, const QString& onConflict,
                                    const QString& startup);
    Q_INVOKABLE bool restoreBackup(const QString& file, const QString& mode, const QString& onConflict,
                                   const QString& startup, const QString& fingerprint);
    Q_INVOKABLE bool recover();
    Q_INVOKABLE void cancelJob();
    Q_INVOKABLE static QString localPath(const QString& fileOrUrl);

    // One-time migration of the M14-M16 GUI preference: written as the
    // startup selection unless startup.json exists. Returns true if written.
    bool migratePreferredPreset(const QString& preferred);

    // Test hooks (fault injection into the store).
    presets::PresetStore::Faults& faults() { return faults_; }

signals:
    void changed();
    void jobChanged();
    void jobFinished(const QString& kind, const QVariantMap& result);

private:
    bool open(presets::PresetStore& store, bool create, QVariantMap* failure) const;
    QVariantMap result(const presets::OpResult& r) const;
    void rewatch();
    static Listing listLibrary(const QString& dir, const presets::PresetStore::Faults& faults);
    void apply(const Listing& l);
    bool startJob(const QString& kind, PresetJobs::Work work);
    void onJobProgress(const QString& kind, const QString& stage, qint64 done, qint64 total);
    void onJobFinished(const QString& kind, const QVariantMap& result);

    QString dir_;
    QString error_;
    QVariantList rows_;
    QString startup_{QStringLiteral("neutral")};
    int revision_{0};
    QFileSystemWatcher watcher_;
    QTimer debounce_;
    presets::PresetStore::Faults faults_;
    PresetJobs jobs_;
    double progress_{-1.0};
    QString progressText_;
    bool cancellable_{false};
    bool reloadPending_{false};
    QVariantMap lastResult_;
};

} // namespace ciayn::gui

Q_DECLARE_METATYPE(ciayn::gui::PresetManager::Listing)
