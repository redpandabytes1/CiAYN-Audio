// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/preset_store.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ciayn::presets {

namespace {

constexpr const char* lock_name = ".lock";
constexpr const char* startup_name = "startup.json";
constexpr std::chrono::milliseconds exclusive_wait{2000};

OpResult fail(std::string code, std::string message)
{
    OpResult r;
    r.ok = false;
    r.code = std::move(code);
    r.message = std::move(message);
    return r;
}

std::string file_of(const std::string& id)
{
    return id + ".json";
}

bool preset_file_name(const std::string& n, std::string& id)
{
    if (n.size() != 37 || n.compare(32, 5, ".json") != 0)
        return false;
    id = n.substr(0, 32);
    return valid_id(id);
}

} // namespace

std::string PresetStore::default_dir()
{
    if (const char* x = std::getenv("XDG_CONFIG_HOME"); x != nullptr && x[0] == '/')
        return std::string(x) + "/CiAYN/presets";
    if (const char* h = std::getenv("HOME"); h != nullptr && h[0] == '/')
        return std::string(h) + "/.config/CiAYN/presets";
    return {};
}

OpResult PresetStore::open(const std::string& dir, bool create, const control::Identity& id)
{
    dir_.reset();
    path_.clear();
    identity_ = id;
    if (dir.empty() || dir.front() != '/')
        return fail("invalid_value", "the preset directory must be an absolute path: '" + dir + "'");
    std::string path = dir;
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    if (create) {
        // A missing parent (".../CiAYN") is created private too; deeper
        // ancestors must exist (never created).
        const std::size_t slash = path.find_last_of('/');
        if (slash != std::string::npos && slash > 0) {
            const std::string parent = path.substr(0, slash);
            struct stat st {};
            if (::lstat(parent.c_str(), &st) != 0 && errno == ENOENT)
                static_cast<void>(::mkdir(parent.c_str(), 0700));
        }
    }
    std::string message;
    control::Fd fd;
    const control::EndpointError e = control::open_secure_dir(path, create, id, fd, message);
    if (e != control::EndpointError::none)
        return fail(e == control::EndpointError::missing ? "not_found" : "insecure_path",
                    "preset directory " + path + ": " + message);
    // open_secure_dir returns an O_PATH descriptor; readdir and fsync need
    // a real one, opened relative to the validated directory itself.
    control::Fd real(::openat(fd.get(), ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!real.valid())
        return fail("io_error", "preset directory " + path + ": " + std::strerror(errno));
    dir_ = std::move(real);
    path_ = path;
    return {};
}

OpResult PresetStore::lock_exclusive(control::DirLock& lock) const
{
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    std::string error;
    if (!lock.lock(dir_.get(), lock_name, control::DirLock::Kind::exclusive, exclusive_wait, error))
        return fail("io_error", error);
    return {};
}

OpResult PresetStore::lock_shared(control::DirLock& lock, std::chrono::milliseconds wait) const
{
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    std::string error;
    control::DirLock::Failure why = control::DirLock::Failure::none;
    if (lock.lock(dir_.get(), lock_name, control::DirLock::Kind::shared, wait, error, &why))
        return {};
    if (why == control::DirLock::Failure::no_lock_file)
        return {};   // read-only directory without a lock file: no writer can hold it
    if (why == control::DirLock::Failure::timeout)
        return fail("busy", "the preset library is being changed (a restore may be in progress); try again");
    return fail("io_error", error);
}

std::vector<Entry> PresetStore::list() const
{
    std::vector<Entry> out;
    static_cast<void>(list(out));
    return out;
}

OpResult PresetStore::list(std::vector<Entry>& out) const
{
    out.clear();
    control::DirLock lock;
    if (OpResult r = lock_shared(lock, reader_wait_); !r.ok)
        return r;
    return list_u(out);
}

OpResult PresetStore::scan(LibraryScan& out) const
{
    control::DirLock lock;
    if (OpResult r = lock_shared(lock, reader_wait_); !r.ok)
        return r;
    return scan_u(out);
}

OpResult PresetStore::read_raw(const std::string& id, std::string& bytes) const
{
    if (!valid_id(id))
        return fail("invalid_value", "not a preset id: '" + id + "'");
    control::DirLock lock;
    if (OpResult r = lock_shared(lock, reader_wait_); !r.ok)
        return r;
    std::string error;
    ++file_reads_;
    const control::ReadResult r = control::read_regular(dir_.get(), file_of(id), max_file_bytes, identity_, bytes, error);
    if (r == control::ReadResult::missing)
        return fail("not_found", "no preset with id " + id);
    if (r != control::ReadResult::ok)
        return fail("invalid_value", error);
    return {};
}

OpResult PresetStore::scan_u(LibraryScan& out, bool with_bytes) const
{
    out = LibraryScan{};
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    const int dup = ::fcntl(dir_.get(), F_DUPFD_CLOEXEC, 0);
    DIR* d = dup >= 0 ? ::fdopendir(dup) : nullptr;
    if (d == nullptr) {
        if (dup >= 0)
            ::close(dup);
        return fail("io_error", std::string("reading the preset directory: ") + std::strerror(errno));
    }
    ::rewinddir(d);
    std::vector<std::string> ids;
    while (const dirent* e = ::readdir(d)) {
        std::string id;
        if (preset_file_name(e->d_name, id))
            ids.push_back(id);
    }
    ::closedir(d);
    std::sort(ids.begin(), ids.end());
    for (const std::string& id : ids) {
        RawFile f;
        f.id = id;
        ++file_reads_;
        f.result = control::read_regular(dir_.get(), file_of(id), max_file_bytes, identity_, f.bytes, f.error);
        if (f.result == control::ReadResult::missing)
            continue;   // removed meanwhile (cannot happen under a lock held by all writers)
        if (!with_bytes)
            f.bytes.clear();
        out.files.push_back(std::move(f));
    }
    std::string error;
    ++file_reads_;
    out.startup_result = control::read_regular(dir_.get(), startup_name, 4096, identity_, out.startup_bytes, error);
    return {};
}

OpResult PresetStore::list_u(std::vector<Entry>& out) const
{
    out.clear();
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    const int dup = ::fcntl(dir_.get(), F_DUPFD_CLOEXEC, 0);
    DIR* d = dup >= 0 ? ::fdopendir(dup) : nullptr;
    if (d == nullptr) {
        if (dup >= 0)
            ::close(dup);
        return fail("io_error", std::string("reading the preset directory: ") + std::strerror(errno));
    }
    ::rewinddir(d);
    std::vector<std::string> ids;
    while (const dirent* e = ::readdir(d)) {
        std::string id;
        if (preset_file_name(e->d_name, id))
            ids.push_back(id);
    }
    ::closedir(d);
    for (const std::string& id : ids) {
        Entry entry;
        entry.id = id;
        std::string text;
        std::string error;
        ++file_reads_;
        const control::ReadResult r =
            control::read_regular(dir_.get(), file_of(id), max_file_bytes, identity_, text, error);
        if (r == control::ReadResult::missing)
            continue;   // removed meanwhile
        if (r != control::ReadResult::ok) {
            entry.status = Status::invalid;
            entry.error = error;
        } else {
            const ParseResult p = parse_preset(text, id, entry.preset);
            entry.status = p.status;
            entry.error = p.error;
        }
        out.push_back(std::move(entry));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
        const std::string& x = a.preset.name.empty() ? a.id : a.preset.name;
        const std::string& y = b.preset.name.empty() ? b.id : b.preset.name;
        std::string lx = x, ly = y;
        std::transform(lx.begin(), lx.end(), lx.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        });
        std::transform(ly.begin(), ly.end(), ly.begin(), [](unsigned char c) {
            return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        });
        return lx != ly ? lx < ly : a.id < b.id;
    });
    return {};
}

OpResult PresetStore::read(const std::string& id, Preset& out) const
{
    if (!valid_id(id))
        return fail("invalid_value", "not a preset id: '" + id + "'");
    control::DirLock lock;
    if (OpResult r = lock_shared(lock, reader_wait_); !r.ok)
        return r;
    return read_u(id, out);
}

OpResult PresetStore::read_u(const std::string& id, Preset& out) const
{
    if (!valid_id(id))
        return fail("invalid_value", "not a preset id: '" + id + "'");
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    std::string text;
    std::string error;
    ++file_reads_;
    const control::ReadResult r =
        control::read_regular(dir_.get(), file_of(id), max_file_bytes, identity_, text, error);
    if (r == control::ReadResult::missing)
        return fail("not_found", "no preset with id " + id);
    if (r != control::ReadResult::ok)
        return fail("invalid_value", error);
    const ParseResult p = parse_preset(text, id, out);
    if (p.status == Status::incompatible)
        return fail("incompatible", p.error);
    if (p.status == Status::invalid)
        return fail("invalid_value", p.error);
    return {};
}

OpResult PresetStore::check_name_free(const std::string& name, const std::string& except_id) const
{
    std::vector<Entry> entries;
    if (OpResult r = list_u(entries); !r.ok)
        return r;
    for (const Entry& e : entries)
        if (e.id != except_id && !e.preset.name.empty() && same_name(e.preset.name, name))
            return fail("exists", "a preset named '" + e.preset.name + "' already exists");
    return {};
}

OpResult PresetStore::write_preset(const Preset& p, bool create)
{
    std::string error;
    bool exists = false;
    const control::WriteFault* f = faults.preset_write.step != 0 ? &faults.preset_write : nullptr;
    if (!control::write_atomic(dir_.get(), file_of(p.id), serialize(p),
                               create ? control::WriteMode::create_new : control::WriteMode::replace, error,
                               &exists, f))
        return fail(exists ? "exists" : "io_error", error);
    return {};
}

OpResult PresetStore::create(const std::string& name_in, const std::string& description,
                             const control::ChainConfig& config, const Source& source,
                             std::uint32_t sample_rate, Preset& out)
{
    const std::string name = trim(name_in);
    if (std::string why = validate_name(name); !why.empty())
        return fail("invalid_value", why);
    if (description.size() > max_description_bytes || !control::json::valid_utf8(description))
        return fail("invalid_value", "the description must be valid UTF-8, at most "
                                         + std::to_string(max_description_bytes) + " bytes");
    if (std::string why = control::check_config(config, 0); !why.empty())
        return fail("invalid_value", why);
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    if (OpResult r = recover_u(); !r.ok)
        return r;
    control::remove_stale_temps(dir_.get(), std::chrono::minutes(10));
    if (OpResult r = check_name_free(name, {}); !r.ok)
        return r;
    Preset p;
    p.id = new_id();
    p.name = name;
    p.description = description;
    p.created = p.modified = now_utc();
    p.revision = 1;
    p.source = source;
    p.created_rate = sample_rate;
    p.config = config;
    if (OpResult r = write_preset(p, true); !r.ok)
        return r;
    return read_u(p.id, out);
}

OpResult PresetStore::update(const std::string& id, std::uint64_t expected_revision,
                             const control::ChainConfig& config, Preset& out)
{
    if (is_factory(id))
        return fail("factory_immutable", "factory preset '" + id + "' cannot be changed");
    if (std::string why = control::check_config(config, 0); !why.empty())
        return fail("invalid_value", why);
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    if (OpResult r = recover_u(); !r.ok)
        return r;
    Preset cur;
    if (OpResult r = read_u(id, cur); !r.ok)
        return r;
    if (cur.revision != expected_revision)
        return fail("conflict", "'" + cur.name + "' was changed elsewhere (revision "
                                    + std::to_string(cur.revision) + ", expected "
                                    + std::to_string(expected_revision) + ")");
    cur.config = config;
    cur.modified = now_utc();
    ++cur.revision;
    if (OpResult r = write_preset(cur, false); !r.ok)
        return r;
    return read_u(id, out);
}

OpResult PresetStore::rename(const std::string& id, std::uint64_t expected_revision, const std::string& name_in,
                             const std::string* description, Preset& out)
{
    if (is_factory(id))
        return fail("factory_immutable", "factory preset '" + id + "' cannot be renamed");
    const std::string name = trim(name_in);
    if (std::string why = validate_name(name); !why.empty())
        return fail("invalid_value", why);
    if (description != nullptr
        && (description->size() > max_description_bytes || !control::json::valid_utf8(*description)))
        return fail("invalid_value", "the description must be valid UTF-8, at most "
                                         + std::to_string(max_description_bytes) + " bytes");
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    if (OpResult r = recover_u(); !r.ok)
        return r;
    Preset cur;
    if (OpResult r = read_u(id, cur); !r.ok)
        return r;
    if (cur.revision != expected_revision)
        return fail("conflict", "'" + cur.name + "' was changed elsewhere (revision "
                                    + std::to_string(cur.revision) + ", expected "
                                    + std::to_string(expected_revision) + ")");
    if (OpResult r = check_name_free(name, id); !r.ok)
        return r;
    cur.name = name;
    if (description != nullptr)
        cur.description = *description;
    cur.modified = now_utc();
    ++cur.revision;
    if (OpResult r = write_preset(cur, false); !r.ok)
        return r;
    return read_u(id, out);
}

OpResult PresetStore::duplicate(const std::string& from, const std::string& name, Preset& out)
{
    Source source;
    control::ChainConfig config;
    std::string description;
    std::uint32_t rate = 0;
    if (is_factory(from)) {
        const auto c = factory_config(from);
        if (!c)
            return fail("not_found", "no factory preset '" + from + "'");
        config = *c;
        source.kind = "factory";
        source.preset = from;
    } else {
        Preset src;
        if (OpResult r = read(from, src); !r.ok)
            return r;
        config = src.config;
        description = src.description;
        rate = src.created_rate;
        source.kind = "custom";
        source.id = src.id;
        source.name = src.name;
    }
    return create(name, description, config, source, rate, out);
}

OpResult PresetStore::startup(Selection& out, bool* is_explicit) const
{
    out = Selection{"factory", "neutral"};
    if (is_explicit != nullptr)
        *is_explicit = false;
    control::DirLock lock;
    if (OpResult r = lock_shared(lock, reader_wait_); !r.ok)
        return r;
    return startup_u(out, is_explicit);
}

OpResult PresetStore::startup_u(Selection& out, bool* is_explicit) const
{
    out = Selection{"factory", "neutral"};
    if (is_explicit != nullptr)
        *is_explicit = false;
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    std::string text;
    std::string error;
    ++file_reads_;
    const control::ReadResult r =
        control::read_regular(dir_.get(), startup_name, 4096, identity_, text, error);
    if (r == control::ReadResult::missing)
        return {};
    if (r != control::ReadResult::ok)
        return fail("invalid_value", error);
    if (std::string why = parse_startup(text, out); !why.empty()) {
        out = Selection{"factory", "neutral"};
        return fail("invalid_value", why);
    }
    if (is_explicit != nullptr)
        *is_explicit = true;
    return {};
}

OpResult PresetStore::set_startup(const std::string& selection)
{
    const auto sel = parse_selection(selection);
    if (!sel)
        return fail("invalid_value", "startup selection must be neutral, demo or custom:<id>");
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    if (OpResult r = recover_u(); !r.ok)
        return r;
    if (sel->kind == "custom") {
        Preset p;
        if (OpResult r = read_u(sel->name, p); !r.ok)
            return r;
    }
    std::string error;
    const control::WriteFault* f = faults.startup_write.step != 0 ? &faults.startup_write : nullptr;
    if (!control::write_atomic(dir_.get(), startup_name, serialize_startup(*sel), control::WriteMode::replace,
                               error, nullptr, f))
        return fail("io_error", error);
    return {};
}

RemoveResult PresetStore::remove(const std::string& id, std::uint64_t expected_revision,
                                 const std::string& startup_replacement)
{
    RemoveResult res;
    const auto bad = [&res](std::string code, std::string message) {
        res.ok = false;
        res.code = std::move(code);
        res.message = std::move(message);
        return res;
    };
    if (is_factory(id))
        return bad("factory_immutable", "factory preset '" + id + "' cannot be deleted");
    if (!valid_id(id))
        return bad("invalid_value", "not a preset id: '" + id + "'");
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return bad(r.code, r.message);
    if (OpResult r = recover_u(); !r.ok)
        return bad(r.code, r.message);

    // 1. The preset (invalid / incompatible files can be deleted too).
    Preset cur;
    const OpResult rd = read_u(id, cur);
    if (!rd.ok && rd.code == "not_found")
        return bad(rd.code, rd.message);
    if (rd.ok && expected_revision != 0 && cur.revision != expected_revision)
        return bad("conflict", "'" + cur.name + "' was changed elsewhere (revision "
                                   + std::to_string(cur.revision) + ", expected "
                                   + std::to_string(expected_revision) + ")");
    Selection before;
    bool before_explicit = false;
    const OpResult st = startup_u(before, &before_explicit);
    res.startup = before.text();

    // 2. Move startup.json off this preset first.
    const bool is_startup = st.ok && before.kind == "custom" && before.name == id;
    if (is_startup) {
        const auto repl = parse_selection(startup_replacement);
        if (!repl)
            return bad("invalid_value", "'" + (rd.ok ? cur.name : id)
                                           + "' is the startup preset: choose a replacement "
                                             "(neutral, demo or custom:<id>)");
        if (repl->kind == "custom") {
            if (repl->name == id)
                return bad("invalid_value", "the replacement cannot be the preset being deleted");
            Preset rp;
            if (OpResult r = read_u(repl->name, rp); !r.ok)
                return bad("invalid_value", "replacement startup preset: " + r.message);
        }
        std::string error;
        const control::WriteFault* f = faults.startup_write.step != 0 ? &faults.startup_write : nullptr;
        if (!control::write_atomic(dir_.get(), startup_name, serialize_startup(*repl),
                                   control::WriteMode::replace, error, nullptr, f)) {
            // The startup file is either unchanged or (dir fsync failed
            // after the rename) already the replacement: report it.
            Selection now;
            static_cast<void>(startup_u(now, nullptr));
            res.startup = now.text();
            res.startup_changed = res.startup != before.text();
            return bad("io_error", "updating the startup selection failed: " + error);
        }
        res.startup_changed = true;
        res.startup = repl->text();
        if (faults.crash_before_unlink)
            return bad("io_error", "injected crash before unlink");
    }

    // 3. Unlink the preset.
    int unlink_rc = 0;
    if (faults.fail_unlink) {
        errno = EIO;
        unlink_rc = -1;
    } else {
        unlink_rc = ::unlinkat(dir_.get(), file_of(id).c_str(), 0);
    }
    if (unlink_rc != 0) {
        const std::string why = std::string("deleting the preset failed: ") + std::strerror(errno);
        if (res.startup_changed) {
            // 4. Restore the previous startup selection.
            std::string error;
            const control::WriteFault* f =
                faults.startup_restore.step != 0 ? &faults.startup_restore : nullptr;
            const bool restored = before_explicit
                ? control::write_atomic(dir_.get(), startup_name, serialize_startup(before),
                                        control::WriteMode::replace, error, nullptr, f)
                : (f == nullptr && ::unlinkat(dir_.get(), startup_name, 0) == 0);
            if (restored) {
                res.startup_changed = false;
                res.startup = before.text();
                return bad("io_error", why + "; the startup selection was restored");
            }
            return bad("io_error", why + "; restoring the startup selection failed too ("
                                       + (error.empty() ? "injected" : error)
                                       + "): startup is now " + res.startup);
        }
        return bad("io_error", why);
    }
    static_cast<void>(::fsync(dir_.get()));
    res.deleted = true;
    return res;
}

Resolved PresetStore::resolve(const std::string& requested, std::chrono::milliseconds wait) const
{
    Resolved out;
    out.requested = requested;
    out.loaded = "neutral";
    out.config = *factory_config("neutral");
    const auto fallback = [&out](std::string why) {
        out.custom = false;
        out.loaded = "neutral";
        out.config = *factory_config("neutral");
        out.preset = Preset {};
        out.error = std::move(why);
        return out;
    };

    // Never read without the shared lock (M18): a writer holding the
    // library (a restore) must not be observed half-way.
    control::DirLock lock;
    if (dir_.valid()) {
        if (OpResult r = lock_shared(lock, wait); !r.ok) {
            fallback(r.code == "busy" ? "preset library busy (a restore is in progress)"
                                      : "preset library lock: " + r.message);
            out.busy = r.code == "busy";
            return out;
        }
    }

    const bool pending = dir_.valid() && restore_pending();
    std::string text = requested;
    if (requested == "startup") {
        if (!dir_.valid())
            return fallback("no preset directory");
        Selection sel;
        // An interrupted restore (its writer died; none is running, since
        // the shared lock was obtained): resolve the pre-restore state
        // without writing anything.
        if (OpResult r = pending ? startup_logical_u(sel) : startup_u(sel, nullptr); !r.ok)
            return fallback(r.message);
        text = sel.text();
    }
    const auto sel = parse_selection(text);
    if (!sel)
        return fallback("unknown preset '" + text + "'");
    if (sel->kind == "factory") {
        out.loaded = sel->name;
        out.config = *factory_config(sel->name);
        return out;
    }
    if (!dir_.valid())
        return fallback("no preset directory");
    Preset p;
    if (OpResult r = pending ? read_logical_u(sel->name, p) : read_u(sel->name, p); !r.ok)
        return fallback("custom preset " + sel->name + ": " + r.message);
    out.custom = true;
    out.loaded = sel->text();
    out.config = p.config;
    out.preset = std::move(p);
    return out;
}

} // namespace ciayn::presets
