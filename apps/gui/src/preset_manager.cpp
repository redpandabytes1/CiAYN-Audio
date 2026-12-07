// SPDX-License-Identifier: GPL-3.0-or-later
#include "preset_manager.h"

#include <ciayn/control/json.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/backup.hpp>
#include <ciayn/presets/transfer.hpp>

#include <QUrl>

#include <chrono>
#include <thread>

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QQmlEngine>

namespace ciayn::gui {

namespace {

PresetManager* g_instance = nullptr;

namespace cj = ciayn::control::json;

QString q(const std::string& s)
{
    return QString::fromStdString(s);
}

std::string s(const QString& q)
{
    return q.toStdString();
}

QString factoryTitle(const QString& name)
{
    return name == QStringLiteral("neutral") ? QObject::tr("Neutral")
           : name == QStringLiteral("demo")  ? QObject::tr("Demo")
                                             : name;
}

QString factoryText(const QString& name)
{
    return name == QStringLiteral("neutral")
               ? QObject::tr("Transparent: flat FIR, clarity, surround and reverb off; limiter at −1 dBFS.")
               : QObject::tr("Moderate settings that activate all five effects.");
}

// get_parameters values (QVariantMap) -> validated configuration.
bool toConfig(const QVariantMap& values, control::ChainConfig& cfg, QString& error)
{
    const QByteArray text = QJsonDocument(QJsonObject::fromVariantMap(values)).toJson(QJsonDocument::Compact);
    cj::Value v;
    cj::ParseError pe;
    if (!cj::parse(std::string_view(text.constData(), static_cast<std::size_t>(text.size())), v, pe)) {
        error = QObject::tr("The values are not valid JSON.");
        return false;
    }
    if (auto e = control::parse_parameter_set(v, true, cfg)) {
        error = q(e->message);
        return false;
    }
    if (const std::string why = control::check_config(cfg, 0); !why.empty()) {
        error = q(why);
        return false;
    }
    return true;
}

QJsonObject configJson(const control::ChainConfig& c)
{
    const std::string text = control::config_json(c).dump();
    return QJsonDocument::fromJson(QByteArray::fromStdString(text)).object();
}

} // namespace

PresetManager::PresetManager(const QString& dir, QObject* parent)
    : QObject(parent)
    , dir_(dir.isEmpty() ? q(presets::PresetStore::default_dir()) : QDir::cleanPath(dir))
{
    debounce_.setSingleShot(true);
    debounce_.setInterval(100);
    connect(&debounce_, &QTimer::timeout, this, &PresetManager::reload);
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { debounce_.start(); });
    connect(&watcher_, &QFileSystemWatcher::fileChanged, this, [this] { debounce_.start(); });
    connect(&jobs_, &PresetJobs::progress, this, &PresetManager::onJobProgress);
    connect(&jobs_, &PresetJobs::finished, this, &PresetManager::onJobFinished);
    reload();
}

PresetManager::~PresetManager()
{
    if (g_instance == this)
        g_instance = nullptr;
}

PresetManager* PresetManager::create(QQmlEngine*, QJSEngine*)
{
    QQmlEngine::setObjectOwnership(g_instance, QQmlEngine::CppOwnership);
    return g_instance;
}

void PresetManager::setInstance(PresetManager* instance)
{
    g_instance = instance;
}

PresetManager* PresetManager::instance()
{
    return g_instance;
}

bool PresetManager::open(presets::PresetStore& store, bool create, QVariantMap* failure) const
{
    if (dir_.isEmpty()) {
        if (failure != nullptr)
            *failure = {{QStringLiteral("ok"), false},
                        {QStringLiteral("code"), QStringLiteral("io_error")},
                        {QStringLiteral("message"), tr("No preset directory (HOME is not set).")}};
        return false;
    }
    const presets::OpResult r = store.open(s(dir_), create);
    if (!r.ok && failure != nullptr)
        *failure = result(r);
    store.faults = faults_;
    return r.ok;
}

QVariantMap PresetManager::result(const presets::OpResult& r) const
{
    return {{QStringLiteral("ok"), r.ok}, {QStringLiteral("code"), q(r.code)}, {QStringLiteral("message"), q(r.message)}};
}

// The library as rows (thread-safe: used on the GUI thread and, after a
// job, on the worker so the GUI thread never lists a large library).
PresetManager::Listing PresetManager::listLibrary(const QString& dir, const presets::PresetStore::Faults& faults)
{
    Listing out;
    presets::PresetStore store;
    bool opened = false;
    if (dir.isEmpty()) {
        out.error = tr("No preset directory (HOME is not set).");
    } else if (const presets::OpResult r = store.open(s(dir), false); r.ok) {
        opened = true;
        store.faults = faults;
    } else if (r.code != "not_found") {
        out.error = q(r.message);
    }
    store.set_reader_wait(std::chrono::milliseconds(300));
    // A library held by a writer (a restore): keep the list, retry shortly.
    const auto busy = [&out](const presets::OpResult& r) {
        out.busy = true;
        out.error = q(r.message);
        return out;
    };
    // An interrupted restore is rolled back (or completed) first.
    if (opened && store.restore_pending()) {
        presets::PresetStore writer;
        if (writer.open(s(dir), false).ok) {
            writer.faults = faults;
            std::string what;
            if (const presets::OpResult r = writer.recover_pending(&what); !r.ok && r.code == "busy")
                return busy(r);
        }
    }

    QString startup = QStringLiteral("neutral");
    if (opened) {
        presets::Selection sel;
        if (presets::OpResult r = store.startup(sel); r.ok)
            startup = q(sel.text());
        else if (r.code == "busy")
            return busy(r);
        else
            out.error = tr("startup.json: %1").arg(q(r.message));
    }
    std::vector<presets::Entry> entries;
    if (opened) {
        if (presets::OpResult r = store.list(entries); !r.ok)
            return busy(r);
    }

    QVariantList rows;
    for (const QString& f : {QStringLiteral("neutral"), QStringLiteral("demo")}) {
        rows << QVariantMap{{QStringLiteral("kind"), QStringLiteral("factory")},
                            {QStringLiteral("id"), f},
                            {QStringLiteral("name"), f},
                            {QStringLiteral("title"), factoryTitle(f)},
                            {QStringLiteral("description"), factoryText(f)},
                            {QStringLiteral("status"), QStringLiteral("ok")},
                            {QStringLiteral("revision"), 0},
                            {QStringLiteral("startup"), startup == f},
                            {QStringLiteral("loadable"), true}};
    }
    for (const presets::Entry& e : entries) {
        const bool ok = e.status == presets::Status::ok || e.status == presets::Status::upgraded;
        QVariantMap row{{QStringLiteral("kind"), QStringLiteral("custom")},
                        {QStringLiteral("id"), q(e.id)},
                        {QStringLiteral("status"), QString::fromLatin1(presets::to_string(e.status))},
                        {QStringLiteral("error"), q(e.error)},
                        {QStringLiteral("startup"), startup == QStringLiteral("custom:") + q(e.id)},
                        {QStringLiteral("loadable"), ok}};
        if (ok) {
            QStringList warnings;
            for (const auto& w : e.preset.warnings)
                warnings << q(w);
            row.insert(QStringLiteral("name"), q(e.preset.name));
            row.insert(QStringLiteral("title"), q(e.preset.name));
            row.insert(QStringLiteral("description"), q(e.preset.description));
            row.insert(QStringLiteral("revision"), static_cast<qulonglong>(e.preset.revision));
            row.insert(QStringLiteral("modified"), q(e.preset.modified));
            row.insert(QStringLiteral("warnings"), warnings);
            row.insert(QStringLiteral("upgraded"), e.preset.upgraded);
        } else {
            row.insert(QStringLiteral("name"), q(e.id));
            row.insert(QStringLiteral("title"), tr("Unreadable preset %1").arg(q(e.id).left(8)));
            row.insert(QStringLiteral("description"), q(e.error));
            row.insert(QStringLiteral("revision"), 0);
        }
        rows << row;
    }
    out.rows = rows;
    out.startup = startup;
    return out;
}

void PresetManager::apply(const Listing& l)
{
    if (l.busy) {
        error_ = l.error;   // keep the rows; retry shortly
        debounce_.start(500);
        emit changed();
        return;
    }
    rows_ = l.rows;
    startup_ = l.startup;
    error_ = l.error;
    ++revision_;
    rewatch();
    emit changed();
}

void PresetManager::reload()
{
    if (jobs_.running()) {
        reloadPending_ = true;   // after the job
        return;
    }
    apply(listLibrary(dir_, faults_));
}

void PresetManager::rewatch()
{
    if (!watcher_.directories().isEmpty())
        watcher_.removePaths(watcher_.directories());
    if (!watcher_.files().isEmpty())
        watcher_.removePaths(watcher_.files());
    if (dir_.isEmpty())
        return;
    // The directory (entries appear / disappear on every atomic write),
    // else its nearest existing parent (until it is created).
    QString d = dir_;
    for (int i = 0; i < 3 && !QFileInfo(d).isDir(); ++i)
        d = QFileInfo(d).path();
    if (QFileInfo(d).isDir())
        watcher_.addPath(d);
}

QString PresetManager::validateName(const QString& name, const QString& exceptId) const
{
    const std::string t = presets::trim(s(name));
    if (const std::string why = presets::validate_name(t); !why.empty())
        return q(why);
    for (const QVariant& v : rows_) {
        const QVariantMap r = v.toMap();
        if (r.value(QStringLiteral("kind")).toString() == QStringLiteral("custom")
            && r.value(QStringLiteral("id")).toString() != exceptId
            && presets::same_name(s(r.value(QStringLiteral("name")).toString()), t))
            return tr("A preset named “%1” already exists.").arg(r.value(QStringLiteral("name")).toString());
    }
    return {};
}

QVariantMap PresetManager::preset(const QString& id) const
{
    for (const QVariant& v : rows_)
        if (v.toMap().value(QStringLiteral("id")).toString() == id)
            return v.toMap();
    return {};
}

bool PresetManager::exists(const QString& id) const
{
    return !preset(id).isEmpty();
}

QString PresetManager::displayName(const QString& selection) const
{
    if (selection == QStringLiteral("neutral") || selection == QStringLiteral("demo"))
        return factoryTitle(selection);
    if (selection.startsWith(QStringLiteral("custom:"))) {
        const QVariantMap r = preset(selection.mid(7));
        return r.isEmpty() ? tr("missing preset") : r.value(QStringLiteral("title")).toString();
    }
    if (selection == QStringLiteral("unsaved"))
        return tr("Unsaved configuration");
    return selection;
}

QVariantList PresetManager::startupReplacements(const QString& excludingId) const
{
    QVariantList out;
    for (const QVariant& v : rows_) {
        const QVariantMap r = v.toMap();
        const QString id = r.value(QStringLiteral("id")).toString();
        if (id == excludingId || !r.value(QStringLiteral("loadable")).toBool())
            continue;
        const bool factory = r.value(QStringLiteral("kind")).toString() == QStringLiteral("factory");
        out << QVariantMap{{QStringLiteral("selection"), factory ? id : QStringLiteral("custom:") + id},
                           {QStringLiteral("title"), r.value(QStringLiteral("title"))}};
    }
    return out;
}

QVariantMap PresetManager::createPreset(const QString& name, const QString& description, const QVariantMap& values,
                                        const QString& source, int sampleRate)
{
    control::ChainConfig cfg;
    QString err;
    if (!toConfig(values, cfg, err))
        return {{QStringLiteral("ok"), false}, {QStringLiteral("code"), QStringLiteral("invalid_value")},
                {QStringLiteral("message"), err}};
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, true, &failure))
        return failure;
    presets::Source src;
    if (const auto sel = presets::parse_selection(s(source))) {
        src.kind = sel->kind;
        if (sel->kind == "factory") {
            src.preset = sel->name;
        } else {
            src.id = sel->name;
            src.name = s(preset(q(sel->name)).value(QStringLiteral("name")).toString());
        }
    }
    presets::Preset out;
    const presets::OpResult r = store.create(presets::trim(s(name)), s(description), cfg, src,
                                             static_cast<std::uint32_t>(std::max(0, sampleRate)), out);
    QVariantMap m = result(r);
    if (r.ok) {
        m.insert(QStringLiteral("id"), q(out.id));
        m.insert(QStringLiteral("name"), q(out.name));
        m.insert(QStringLiteral("revision"), static_cast<qulonglong>(out.revision));
    }
    reload();
    return m;
}

QVariantMap PresetManager::updatePreset(const QString& id, int revision, const QVariantMap& values)
{
    control::ChainConfig cfg;
    QString err;
    if (!toConfig(values, cfg, err))
        return {{QStringLiteral("ok"), false}, {QStringLiteral("code"), QStringLiteral("invalid_value")},
                {QStringLiteral("message"), err}};
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, true, &failure))
        return failure;
    presets::Preset out;
    const presets::OpResult r = store.update(s(id), static_cast<std::uint64_t>(std::max(0, revision)), cfg, out);
    QVariantMap m = result(r);
    if (r.ok) {
        m.insert(QStringLiteral("id"), q(out.id));
        m.insert(QStringLiteral("name"), q(out.name));
        m.insert(QStringLiteral("revision"), static_cast<qulonglong>(out.revision));
    }
    reload();
    return m;
}

QVariantMap PresetManager::renamePreset(const QString& id, int revision, const QString& name)
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, true, &failure))
        return failure;
    presets::Preset out;
    const presets::OpResult r =
        store.rename(s(id), static_cast<std::uint64_t>(std::max(0, revision)), presets::trim(s(name)), nullptr, out);
    QVariantMap m = result(r);
    if (r.ok) {
        m.insert(QStringLiteral("id"), q(out.id));
        m.insert(QStringLiteral("name"), q(out.name));
        m.insert(QStringLiteral("revision"), static_cast<qulonglong>(out.revision));
    }
    reload();
    return m;
}

QVariantMap PresetManager::duplicatePreset(const QString& from, const QString& name)
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, true, &failure))
        return failure;
    presets::Preset out;
    const presets::OpResult r = store.duplicate(s(from), presets::trim(s(name)), out);
    QVariantMap m = result(r);
    if (r.ok) {
        m.insert(QStringLiteral("id"), q(out.id));
        m.insert(QStringLiteral("name"), q(out.name));
        m.insert(QStringLiteral("revision"), static_cast<qulonglong>(out.revision));
    }
    reload();
    return m;
}

QVariantMap PresetManager::removePreset(const QString& id, int revision, const QString& startupReplacement)
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, false, &failure))
        return failure;
    const presets::RemoveResult r =
        store.remove(s(id), static_cast<std::uint64_t>(std::max(0, revision)), s(startupReplacement));
    QVariantMap m = result(r);
    m.insert(QStringLiteral("deleted"), r.deleted);
    m.insert(QStringLiteral("startupChanged"), r.startup_changed);
    m.insert(QStringLiteral("startup"), q(r.startup));
    reload();
    return m;
}

QVariantMap PresetManager::setStartup(const QString& selection)
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, true, &failure))
        return failure;
    const presets::OpResult r = store.set_startup(s(selection));
    reload();
    return result(r);
}

QVariantMap PresetManager::read(const QString& id) const
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, false, &failure))
        return failure;
    presets::Preset p;
    const presets::OpResult r = store.read(s(id), p);
    QVariantMap m = result(r);
    if (r.ok) {
        m.insert(QStringLiteral("id"), q(p.id));
        m.insert(QStringLiteral("name"), q(p.name));
        m.insert(QStringLiteral("revision"), static_cast<qulonglong>(p.revision));
        m.insert(QStringLiteral("parameters"), configJson(p.config).toVariantMap());
    }
    return m;
}

QJsonObject PresetManager::parameters(const QString& id, QString* error) const
{
    presets::PresetStore store;
    QVariantMap failure;
    if (!open(store, false, &failure)) {
        if (error != nullptr)
            *error = failure.value(QStringLiteral("message")).toString();
        return {};
    }
    presets::Preset p;
    if (const presets::OpResult r = store.read(s(id), p); !r.ok) {
        if (error != nullptr)
            *error = q(r.message);
        return {};
    }
    return configJson(p.config);
}

QString PresetManager::parametersJson(const QString& id) const
{
    const QJsonObject o = parameters(id);
    return o.isEmpty() ? QString() : QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
}

bool PresetManager::migratePreferredPreset(const QString& preferred)
{
    if (preferred != QStringLiteral("neutral") && preferred != QStringLiteral("demo"))
        return false;
    presets::PresetStore store;
    if (!open(store, true, nullptr))
        return false;
    presets::Selection sel;
    bool is_explicit = false;
    if (!store.startup(sel, &is_explicit).ok || is_explicit)
        return false;
    const bool ok = store.set_startup(s(preferred)).ok;
    reload();
    return ok;
}

} // namespace ciayn::gui

// ---------------------------------------------------------------- M18 jobs

namespace ciayn::gui {

namespace {

QVariantList qstrings(const std::vector<std::string>& v)
{
    QVariantList out;
    for (const auto& x : v)
        out << q(x);
    return out;
}

QVariantMap fail(const presets::OpResult& r)
{
    return {{QStringLiteral("ok"), false}, {QStringLiteral("code"), q(r.code)}, {QStringLiteral("message"), q(r.message)}};
}

QVariantMap fail(const QString& code, const QString& message)
{
    return {{QStringLiteral("ok"), false}, {QStringLiteral("code"), code}, {QStringLiteral("message"), message}};
}

presets::ImportOptions importOptions(const QString& name, const QString& onConflict)
{
    presets::ImportOptions o;
    o.name = s(name);
    o.on_conflict = onConflict == QStringLiteral("skip") ? presets::NamePolicy::skip : presets::NamePolicy::rename;
    return o;
}

presets::RestoreOptions restoreOptions(const QString& mode, const QString& onConflict, const QString& startup)
{
    presets::RestoreOptions o;
    o.mode = mode == QStringLiteral("replace") ? presets::RestoreMode::replace : presets::RestoreMode::merge;
    o.on_conflict = onConflict == QStringLiteral("keep-both")    ? presets::ConflictPolicy::keep_both
                    : onConflict == QStringLiteral("use-backup") ? presets::ConflictPolicy::use_backup
                                                                 : presets::ConflictPolicy::keep_local;
    o.startup = startup == QStringLiteral("backup") ? presets::StartupPolicy::backup : presets::StartupPolicy::keep;
    return o;
}

QVariantMap importPlanMap(const presets::ImportPlan& p)
{
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("status"), QString::fromLatin1(presets::to_string(p.status))},
            {QStringLiteral("action"), q(p.action)},
            {QStringLiteral("name"), q(p.candidate.name)},
            {QStringLiteral("description"), q(p.candidate.description)},
            {QStringLiteral("finalName"), q(p.final_name)},
            {QStringLiteral("finalId"), q(p.final_id)},
            {QStringLiteral("origin"), q(p.origin)},
            {QStringLiteral("exportedBy"), q(p.exported_by)},
            {QStringLiteral("warnings"), qstrings(p.warnings)},
            {QStringLiteral("summary"), qstrings(p.summary)},
            {QStringLiteral("idConflict"), p.id_conflict},
            {QStringLiteral("nameConflict"), p.name_conflict},
            {QStringLiteral("migration"), p.migration},
            {QStringLiteral("importable"), p.importable()},
            {QStringLiteral("error"), q(p.error)},
            {QStringLiteral("fingerprint"), q(p.fingerprint)}};
}

void putPlan(QVariantMap& m, const presets::RestorePlan& p)
{
    QVariantList items, omitted;
    QVariantMap counts;
    for (const presets::RestoreItem& i : p.items) {
        const QVariantMap v{{QStringLiteral("id"), q(i.id)},
                            {QStringLiteral("name"), q(i.name)},
                            {QStringLiteral("status"), q(i.status)},
                            {QStringLiteral("action"), q(i.action)},
                            {QStringLiteral("reason"), q(i.reason)},
                            {QStringLiteral("finalId"), q(i.final_id)},
                            {QStringLiteral("finalName"), q(i.final_name)}};
        items << v;
        if (i.action == "omitted")
            omitted << v;
        counts.insert(q(i.action), counts.value(q(i.action)).toInt() + 1);
    }
    m.insert(QStringLiteral("items"), items);
    m.insert(QStringLiteral("omitted"), omitted);
    m.insert(QStringLiteral("counts"), counts);
    m.insert(QStringLiteral("notManaged"), qstrings(p.not_managed));
    m.insert(QStringLiteral("startupBefore"), q(p.startup_before));
    m.insert(QStringLiteral("startupAfter"), q(p.startup_after));
    m.insert(QStringLiteral("planWarnings"), qstrings(p.warnings));
    m.insert(QStringLiteral("needsSnapshot"), p.needs_snapshot);
    m.insert(QStringLiteral("exact"), p.exact);
    m.insert(QStringLiteral("fingerprint"), q(p.fingerprint));
    m.insert(QStringLiteral("mode"), p.options.mode == presets::RestoreMode::replace ? QStringLiteral("replace")
                                                                                  : QStringLiteral("merge"));
}

// A chosen file must be an absolute path (never relative to the GUI's
// working directory).
bool badPath(const std::string& path, QVariantMap& failure)
{
    if (!path.empty() && path.front() == '/')
        return false;
    failure = fail(QStringLiteral("invalid_value"), QObject::tr("Choose a file (no file was given)."));
    return true;
}

// Reads and verifies a backup file (worker thread).
bool loadBackup(const std::string& path, const presets::Progress& progress, presets::VerifyResult& v, QVariantMap& failure)
{
    std::string text;
    if (progress)
        static_cast<void>(progress(presets::Stage::reading, 0, 1));
    if (presets::OpResult r = presets::read_input(path, presets::max_backup_bytes, text); !r.ok) {
        failure = fail(r.code == "invalid_value" ? QStringLiteral("integrity") : q(r.code), q(r.message));
        return false;
    }
    v = presets::verify_backup(text, progress);
    if (v.cancelled) {
        failure = fail(QStringLiteral("cancelled"), QObject::tr("Cancelled."));
        return false;
    }
    if (!v.ok) {
        failure = fail(QStringLiteral("integrity"), QObject::tr("The backup cannot be used: %1").arg(q(v.error)));
        failure.insert(QStringLiteral("verified"), false);
        return false;
    }
    return true;
}

} // namespace

QString PresetManager::localPath(const QString& fileOrUrl)
{
    if (fileOrUrl.startsWith(QStringLiteral("file:")))
        return QUrl(fileOrUrl).toLocalFile();
    return fileOrUrl;
}

bool PresetManager::startJob(const QString& kind, PresetJobs::Work work)
{
    if (jobs_.running() || dir_.isEmpty())
        return false;
    const QString dir = dir_;
    const presets::PresetStore::Faults faults = faults_;
    auto wrapped = [dir, faults, work = std::move(work)](const presets::Progress& progress) {
        QVariantMap r = work(progress);
        // The new list, built here so the GUI thread never lists a large
        // library itself.
        r.insert(QStringLiteral("_listing"), QVariant::fromValue(listLibrary(dir, faults)));
        return r;
    };
    if (!jobs_.start(kind, std::move(wrapped)))
        return false;
    progress_ = -1.0;
    progressText_ = tr("Starting…");
    cancellable_ = true;
    emit jobChanged();
    return true;
}

void PresetManager::onJobProgress(const QString& kind, const QString& stage, qint64 done, qint64 total)
{
    static_cast<void>(kind);
    progress_ = total > 0 ? static_cast<double>(done) / static_cast<double>(total) : -1.0;
    const QString text = stage == QStringLiteral("reading")     ? tr("Reading…")
                         : stage == QStringLiteral("hashing")   ? tr("Computing checksums…")
                         : stage == QStringLiteral("verifying") ? tr("Verifying checksums…")
                         : stage == QStringLiteral("snapshot")  ? tr("Saving a safety copy of the library…")
                         : stage == QStringLiteral("staging")   ? tr("Preparing files…")
                         : stage == QStringLiteral("applying")  ? tr("Applying the restore…")
                                                                : tr("Finishing…");
    progressText_ = total > 0 ? tr("%1 %2 of %3").arg(text).arg(done).arg(total) : text;
    // From the exclusive phase on, a restore runs to its end.
    if (stage == QStringLiteral("applying") || stage == QStringLiteral("cleanup"))
        cancellable_ = false;
    emit jobChanged();
}

void PresetManager::onJobFinished(const QString& kind, const QVariantMap& result)
{
    lastResult_ = result;
    const Listing listing = lastResult_.take(QStringLiteral("_listing")).value<Listing>();
    lastResult_.insert(QStringLiteral("kind"), kind);
    progress_ = -1.0;
    progressText_.clear();
    cancellable_ = false;
    emit jobChanged();
    reloadPending_ = false;
    apply(listing);
    emit jobFinished(kind, lastResult_);
}

void PresetManager::cancelJob()
{
    if (jobs_.running() && cancellable_)
        jobs_.cancel();
}

bool PresetManager::exportPreset(const QString& id, const QString& file, bool overwrite)
{
    const std::string dir = s(dir_), ref = s(id), path = s(localPath(file));
    const presets::PresetStore::Faults faults = faults_;
    return startJob(QStringLiteral("export"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        presets::PresetStore store;
        static_cast<void>(store.open(dir, false));
        store.faults = faults;
        static_cast<void>(progress(presets::Stage::reading, 0, 1));
        std::string text, name;
        if (presets::OpResult r = presets::make_export(store, ref, text, &name); !r.ok)
            return fail(r);
        if (presets::OpResult r = presets::write_output(path, text, overwrite); !r.ok)
            return fail(r);
        static_cast<void>(progress(presets::Stage::reading, 1, 1));
        return {{QStringLiteral("ok"), true},
                {QStringLiteral("name"), q(name)},
                {QStringLiteral("file"), q(path)},
                {QStringLiteral("message"), tr("Exported “%1” to %2.").arg(q(name), q(path))}};
    });
}

bool PresetManager::previewImport(const QString& file, const QString& name, const QString& onConflict)
{
    const std::string dir = s(dir_), path = s(localPath(file));
    const presets::ImportOptions opt = importOptions(name, onConflict);
    return startJob(QStringLiteral("previewImport"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        static_cast<void>(progress(presets::Stage::reading, 0, 1));
        std::string text;
        if (presets::OpResult r = presets::read_input(path, presets::max_import_bytes, text); !r.ok)
            return fail(r);
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, true); !r.ok)
            return fail(r);
        const presets::ImportPlan plan = presets::plan_import(store, text, opt);
        if (!plan.code.empty())
            return fail(q(plan.code), q(plan.error));
        QVariantMap m = importPlanMap(plan);
        m.insert(QStringLiteral("file"), q(path));
        return m;
    });
}

bool PresetManager::importPreset(const QString& file, const QString& name, const QString& onConflict,
                                 const QString& fingerprint)
{
    const std::string dir = s(dir_), path = s(localPath(file)), fp = s(fingerprint);
    const presets::ImportOptions opt = importOptions(name, onConflict);
    const presets::PresetStore::Faults faults = faults_;
    return startJob(QStringLiteral("import"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        static_cast<void>(progress(presets::Stage::reading, 0, 1));
        std::string text;
        if (presets::OpResult r = presets::read_input(path, presets::max_import_bytes, text); !r.ok)
            return fail(r);
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, true); !r.ok)
            return fail(r);
        store.faults = faults;
        presets::ImportPlan plan;
        presets::Preset out;
        if (presets::OpResult r = store.import_preset(text, opt, fp, plan, out); !r.ok)
            return fail(r);
        QVariantMap m = importPlanMap(plan);
        m.insert(QStringLiteral("imported"), plan.action == "create");
        m.insert(QStringLiteral("presetId"), q(out.id));
        m.insert(QStringLiteral("message"), plan.action == "create"
                                                ? tr("Imported “%1”.").arg(q(out.name))
                                                : tr("“%1” is already in your presets; nothing was changed.").arg(q(plan.final_name)));
        return m;
    });
}

bool PresetManager::createBackup(const QString& file, bool overwrite)
{
    const std::string dir = s(dir_), path = s(localPath(file));
    const presets::PresetStore::Faults faults = faults_;
    return startJob(QStringLiteral("backup"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, true); !r.ok)
            return fail(r);
        store.faults = faults;
        std::string text;
        presets::Backup info;
        if (presets::OpResult r = presets::make_backup(store, text, &info, progress); !r.ok)
            return fail(r);
        if (presets::OpResult r = presets::write_output(path, text, overwrite); !r.ok)
            return fail(r);
        int unloadable = 0;
        for (const auto& e : info.entries)
            unloadable += e.status == presets::Status::invalid || e.status == presets::Status::incompatible;
        QVariantList excluded;
        for (const auto& x : info.excluded)
            excluded << QVariantMap{{QStringLiteral("file"), q(x.id + ".json")}, {QStringLiteral("reason"), q(x.reason)}};
        QString msg = tr("Backed up %n preset file(s) to %1.", nullptr, static_cast<int>(info.entries.size())).arg(q(path));
        if (unloadable > 0)
            msg += QLatin1Char(' ') + tr("%n unreadable preset file(s) were included as they are.", nullptr, unloadable);
        if (!excluded.isEmpty())
            msg += QLatin1Char(' ') + tr("%n unsafe file(s) were left out (listed below).", nullptr, static_cast<int>(excluded.size()));
        return {{QStringLiteral("ok"), true},
                {QStringLiteral("file"), q(path)},
                {QStringLiteral("entries"), static_cast<int>(info.entries.size())},
                {QStringLiteral("unloadable"), unloadable},
                {QStringLiteral("excluded"), excluded},
                {QStringLiteral("bytes"), static_cast<qulonglong>(text.size())},
                {QStringLiteral("message"), msg}};
    });
}

bool PresetManager::previewRestore(const QString& file, const QString& mode, const QString& onConflict,
                                   const QString& startup)
{
    const std::string dir = s(dir_), path = s(localPath(file));
    const presets::RestoreOptions opt = restoreOptions(mode, onConflict, startup);
    return startJob(QStringLiteral("previewRestore"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        presets::VerifyResult v;
        QVariantMap failure;
        if (!loadBackup(path, progress, v, failure))
            return failure;
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, true); !r.ok)
            return fail(r);
        presets::RestorePlan plan;
        if (presets::OpResult r = presets::plan_restore(store, v.backup, opt, plan); !r.ok)
            return fail(r);
        QVariantMap m{{QStringLiteral("ok"), true},
                      {QStringLiteral("verified"), true},
                      {QStringLiteral("file"), q(path)},
                      {QStringLiteral("entries"), static_cast<int>(v.backup.entries.size())},
                      {QStringLiteral("excluded"), static_cast<int>(v.backup.excluded.size())},
                      {QStringLiteral("createdAt"), q(v.backup.created_at)},
                      {QStringLiteral("warnings"), qstrings(v.warnings)}};
        putPlan(m, plan);
        return m;
    });
}

bool PresetManager::restoreBackup(const QString& file, const QString& mode, const QString& onConflict,
                                  const QString& startup, const QString& fingerprint)
{
    const std::string dir = s(dir_), path = s(localPath(file)), fp = s(fingerprint);
    const presets::RestoreOptions opt = restoreOptions(mode, onConflict, startup);
    const presets::PresetStore::Faults faults = faults_;
    return startJob(QStringLiteral("restore"), [=](const presets::Progress& progress) -> QVariantMap {
        if (QVariantMap bad; badPath(path, bad))
            return bad;
        presets::VerifyResult v;
        QVariantMap failure;
        if (!loadBackup(path, progress, v, failure))
            return failure;
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, true); !r.ok)
            return fail(r);
        store.faults = faults;
        presets::RestorePlan plan;
        const presets::RestoreResult r = store.restore(v.backup, opt, fp, progress, &plan);
        QVariantMap m{{QStringLiteral("ok"), r.ok},
                      {QStringLiteral("code"), q(r.code)},
                      {QStringLiteral("cancelled"), r.cancelled},
                      {QStringLiteral("file"), q(path)},
                      {QStringLiteral("snapshot"), q(r.snapshot)},
                      {QStringLiteral("written"), static_cast<int>(r.written)},
                      {QStringLiteral("removed"), static_cast<int>(r.removed)}};
        putPlan(m, plan);
        m.insert(QStringLiteral("exact"), r.ok && r.exact);   // the outcome, not the plan
        if (!r.ok) {
            m.insert(QStringLiteral("message"), r.cancelled ? tr("Restore cancelled; nothing was changed.") : q(r.message));
            return m;
        }
        const int omitted = static_cast<int>(plan.omitted().size());
        QString msg = r.exact ? tr("Restored exactly: the library now matches the backup.")
                      : omitted > 0 || !plan.not_managed.empty()
                          ? tr("Restored with omissions: %n item(s) were not restored (listed below).", nullptr,
                               omitted + static_cast<int>(plan.not_managed.size()))
                          : tr("Restored: the backup was merged into your presets.");
        if (!r.snapshot.empty())
            msg += QLatin1Char(' ') + tr("A safety copy of the previous library was saved to %1.").arg(q(r.snapshot));
        m.insert(QStringLiteral("message"), msg);
        return m;
    });
}

bool PresetManager::recover()
{
    const std::string dir = s(dir_);
    return startJob(QStringLiteral("recover"), [=](const presets::Progress&) -> QVariantMap {
        presets::PresetStore store;
        if (presets::OpResult r = store.open(dir, false); !r.ok)
            return fail(r);
        std::string what;
        if (presets::OpResult r = store.recover_pending(&what); !r.ok)
            return fail(r);
        return {{QStringLiteral("ok"), true},
                {QStringLiteral("what"), q(what)},
                {QStringLiteral("message"), what.empty() ? tr("Nothing to recover.")
                                            : what == "rolled_back"
                                                ? tr("An interrupted restore was undone: your presets are as before it.")
                                                : tr("An interrupted restore was completed.")}};
    });
}

} // namespace ciayn::gui
