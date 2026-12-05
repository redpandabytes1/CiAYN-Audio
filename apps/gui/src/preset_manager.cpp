#include "preset_manager.h"

#include <ciayn/control/json.hpp>
#include <ciayn/control/param_json.hpp>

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

void PresetManager::reload()
{
    presets::PresetStore store;
    QVariantMap failure;
    const bool opened = open(store, false, &failure);
    QString err;
    if (!opened && failure.value(QStringLiteral("code")).toString() != QStringLiteral("not_found"))
        err = failure.value(QStringLiteral("message")).toString();

    QString startup = QStringLiteral("neutral");
    if (opened) {
        presets::Selection sel;
        if (presets::OpResult r = store.startup(sel); r.ok)
            startup = q(sel.text());
        else
            err = tr("startup.json: %1").arg(q(r.message));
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
    if (opened) {
        for (const presets::Entry& e : store.list()) {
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
    }
    rows_ = rows;
    startup_ = startup;
    error_ = err;
    ++revision_;
    rewatch();
    emit changed();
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
