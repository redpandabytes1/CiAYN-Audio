// SPDX-License-Identifier: GPL-3.0-or-later
// The restore transaction, its journal, crash recovery and the read-only
// pre-restore view (M18 §4.2–4.5).
//
// Invariant at every instant: every preset-named file is complete (each
// step is a single write_atomic / renameat / unlinkat) and startup.json
// names an existing file. Phases:
//   A snapshot  B stage .restore-<txn>-<id>.new           (shared lock)
//   C begin: recover, re-scan, fingerprint check           (exclusive lock)
//   D journal "prepared"  E originals .restore-<txn>-<id>.orig, "applying"
//   F safe startup  G apply  H final startup  I "committed"  J cleanup
// A crash before I rolls back to the old library, after I completes the new
// one; recovery is idempotent.

#include <ciayn/presets/backup.hpp>
#include <ciayn/presets/digest.hpp>
#include <ciayn/presets/preset_store.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace ciayn::presets {

namespace json = control::json;

namespace {

constexpr const char* journal_name = ".restore-journal";
constexpr const char* startup_name = "startup.json";
constexpr const char* snapshot_dir = "snapshots";
constexpr std::size_t snapshots_kept = 5;

OpResult fail(std::string code, std::string message)
{
    OpResult r;
    r.ok = false;
    r.code = std::move(code);
    r.message = std::move(message);
    return r;
}

struct Journal {
    std::string txn;
    std::string state;   // prepared | applying | committed
    std::string old_startup{"neutral"};
    bool old_explicit{false};
    std::string new_startup{"neutral"};
    std::vector<std::string> create, replace, remove;
};

std::string serialize_journal(const Journal& j)
{
    json::Value doc = json::Value::object();
    doc.set("format", "ciayn-restore-journal");
    doc.set("txn", j.txn);
    doc.set("state", j.state);
    doc.set("old_startup", j.old_startup);
    doc.set("old_startup_explicit", j.old_explicit);
    doc.set("new_startup", j.new_startup);
    for (const auto& [key, list] : {std::pair<const char*, const std::vector<std::string>*>{"create", &j.create},
                                    {"replace", &j.replace},
                                    {"remove", &j.remove}}) {
        json::Value a = json::Value::array();
        for (const std::string& id : *list)
            a.push(id);
        doc.set(key, std::move(a));
    }
    return doc.dump() + "\n";
}

bool parse_journal(const std::string& text, Journal& j)
{
    json::Limits lim;
    lim.max_members = 2000;
    lim.max_total_values = 8000;
    json::Value doc;
    json::ParseError e;
    if (!json::parse(text, doc, e, lim) || !doc.is_object())
        return false;
    const auto str = [&](const char* k, std::string& out) {
        const json::Value* v = doc.find(k);
        if (v == nullptr || !v->is_string())
            return false;
        out = v->as_string();
        return true;
    };
    if (!str("txn", j.txn) || !str("state", j.state) || !str("old_startup", j.old_startup)
        || !str("new_startup", j.new_startup))
        return false;
    if (j.txn.empty() || j.txn.size() > 32
        || !std::all_of(j.txn.begin(), j.txn.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }))
        return false;
    if (j.state != "prepared" && j.state != "applying" && j.state != "committed")
        return false;
    if (!parse_selection(j.old_startup) || !parse_selection(j.new_startup))
        return false;
    const json::Value* ex = doc.find("old_startup_explicit");
    j.old_explicit = ex != nullptr && ex->is_bool() && ex->as_bool();
    for (const auto& [key, list] : {std::pair<const char*, std::vector<std::string>*>{"create", &j.create},
                                    {"replace", &j.replace},
                                    {"remove", &j.remove}}) {
        const json::Value* a = doc.find(key);
        if (a == nullptr || !a->is_array())
            return false;
        for (const json::Value& v : a->items()) {
            if (!v.is_string() || !valid_id(v.as_string()))
                return false;
            list->push_back(v.as_string());
        }
    }
    return true;
}

std::string staged(const std::string& txn, const std::string& id, const char* kind)
{
    return ".restore-" + txn + "-" + id + "." + kind;
}

bool contains(const std::vector<std::string>& v, const std::string& x)
{
    return std::find(v.begin(), v.end(), x) != v.end();
}

std::string compact_utc()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm {};
    ::gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y%m%dT%H%M%SZ", &tm);
    return buf;
}

// Names in `dirfd` starting with `prefix`.
std::vector<std::string> names_with_prefix(int dirfd, const std::string& prefix)
{
    std::vector<std::string> out;
    const int dup = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
    DIR* d = dup >= 0 ? ::fdopendir(dup) : nullptr;
    if (d == nullptr) {
        if (dup >= 0)
            ::close(dup);
        return out;
    }
    ::rewinddir(d);
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n.compare(0, prefix.size(), prefix) == 0)
            out.push_back(n);
    }
    ::closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

bool PresetStore::restore_pending() const
{
    struct stat st {};
    return dir_.valid() && ::fstatat(dir_.get(), journal_name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

// ---------------------------------------------------------------- recovery

OpResult PresetStore::recover_pending(std::string* what)
{
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    return recover_u(what);
}

OpResult PresetStore::recover_u(std::string* what)
{
    if (what != nullptr)
        what->clear();
    if (!dir_.valid())
        return fail("io_error", "the preset store is not open");
    std::string text, error;
    const control::ReadResult rr = control::read_regular(dir_.get(), journal_name, 1 << 20, identity_, text, error);
    if (rr == control::ReadResult::missing) {
        // Staging files of a restore that died before its journal: removed
        // once old (a running restore's fresh files are left alone).
        const auto now = std::chrono::system_clock::now();
        for (const std::string& n : names_with_prefix(dir_.get(), ".restore-")) {
            struct stat st {};
            if (::fstatat(dir_.get(), n.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
                continue;
            const auto mtime = std::chrono::system_clock::time_point(std::chrono::seconds(st.st_mtim.tv_sec));
            if (now - mtime > std::chrono::minutes(10))
                static_cast<void>(::unlinkat(dir_.get(), n.c_str(), 0));
        }
        return {};
    }
    Journal j;
    if (rr != control::ReadResult::ok || !parse_journal(text, j))
        return fail("io_error", "an interrupted restore left an unreadable journal (" + std::string(journal_name)
                                    + "); the preset library is left unchanged");
    int steps = 0;
    const auto step = [&]() {
        return faults.recovery_crash_after != 0 && ++steps >= faults.recovery_crash_after;
    };
    const auto write_startup = [&](const std::string& sel_text, bool is_explicit) {
        std::string e;
        if (!is_explicit) {
            if (::unlinkat(dir_.get(), startup_name, 0) != 0 && errno != ENOENT)
                return false;
            return ::fsync(dir_.get()) == 0 || true;
        }
        return control::write_atomic(dir_.get(), startup_name, serialize_startup(*parse_selection(sel_text)),
                                     control::WriteMode::replace, e);
    };
    if (j.state != "committed") {
        // Roll back to the old library.
        // 1. Startup to neutral if it may name a created / replaced / removed file.
        Selection cur;
        bool cur_explicit = false;
        static_cast<void>(startup_u(cur, &cur_explicit));
        if (cur.kind == "custom"
            && (contains(j.create, cur.name) || contains(j.replace, cur.name) || contains(j.remove, cur.name))) {
            if (!write_startup("neutral", true))
                return fail("io_error", "recovery: resetting the startup selection failed");
        }
        if (step())
            return fail("io_error", "injected crash during recovery");
        // 2. Created files go.
        for (const std::string& id : j.create) {
            if (::unlinkat(dir_.get(), (id + ".json").c_str(), 0) != 0 && errno != ENOENT)
                return fail("io_error", "recovery: removing " + id + ": " + std::strerror(errno));
            if (step())
                return fail("io_error", "injected crash during recovery");
        }
        // 3. Originals come back (a missing .orig: the file was never touched,
        //    or it was already put back).
        for (const auto* list : {&j.replace, &j.remove}) {
            for (const std::string& id : *list) {
                const std::string orig = staged(j.txn, id, "orig");
                if (::renameat(dir_.get(), orig.c_str(), dir_.get(), (id + ".json").c_str()) != 0 && errno != ENOENT)
                    return fail("io_error", "recovery: restoring " + id + ": " + std::strerror(errno));
                if (step())
                    return fail("io_error", "injected crash during recovery");
            }
        }
        static_cast<void>(::fsync(dir_.get()));
        // 4. The old startup selection.
        if (!write_startup(j.old_startup, j.old_explicit))
            return fail("io_error", "recovery: restoring the startup selection failed");
        if (step())
            return fail("io_error", "injected crash during recovery");
        if (what != nullptr)
            *what = "rolled_back";
    } else if (what != nullptr) {
        *what = "completed";
    }
    // 5. Staging files, then the journal.
    for (const std::string& n : names_with_prefix(dir_.get(), ".restore-" + j.txn + "-"))
        static_cast<void>(::unlinkat(dir_.get(), n.c_str(), 0));
    if (::unlinkat(dir_.get(), journal_name, 0) != 0 && errno != ENOENT)
        return fail("io_error", std::string("recovery: removing the journal: ") + std::strerror(errno));
    static_cast<void>(::fsync(dir_.get()));
    return {};
}

// ---------------------------------------------------------------- logical view

OpResult PresetStore::startup_logical_u(Selection& out) const
{
    std::string text, error;
    Journal j;
    if (control::read_regular(dir_.get(), journal_name, 1 << 20, identity_, text, error) != control::ReadResult::ok
        || !parse_journal(text, j))
        return startup_u(out, nullptr);
    if (j.state == "committed")
        return startup_u(out, nullptr);
    out = *parse_selection(j.old_startup);
    return {};
}

OpResult PresetStore::read_logical_u(const std::string& id, Preset& out) const
{
    std::string text, error;
    Journal j;
    if (control::read_regular(dir_.get(), journal_name, 1 << 20, identity_, text, error) != control::ReadResult::ok
        || !parse_journal(text, j) || j.state == "committed")
        return read_u(id, out);
    if (contains(j.create, id))
        return fail("not_found", "no preset with id " + id);
    if (contains(j.replace, id) || contains(j.remove, id)) {
        std::string bytes;
        ++file_reads_;
        const control::ReadResult r =
            control::read_regular(dir_.get(), staged(j.txn, id, "orig"), max_file_bytes, identity_, bytes, error);
        if (r == control::ReadResult::ok) {
            const ParseResult p = parse_preset(bytes, id, out);
            if (p.status == Status::ok || p.status == Status::upgraded)
                return {};
            return fail(p.status == Status::incompatible ? "incompatible" : "invalid_value", p.error);
        }
        // No saved original: the file was not touched yet.
    }
    return read_u(id, out);
}

// ---------------------------------------------------------------- transaction

RestoreResult PresetStore::restore(const Backup& backup, const RestoreOptions& options,
                                   const std::string& expected_fingerprint, const Progress& progress,
                                   RestorePlan* plan_out)
{
    RestoreResult res;
    const auto bad = [&res](std::string code, std::string message) {
        res.ok = false;
        res.code = std::move(code);
        res.message = std::move(message);
        return res;
    };
    const auto cancel_requested = [&](Stage s, std::size_t d, std::size_t t) {
        return progress && !progress(s, d, t);
    };
    const auto report = [&](Stage s, std::size_t d, std::size_t t) {
        if (progress)
            static_cast<void>(progress(s, d, t));
    };
    const auto fault = [this](char phase, int index = -1) {
        const RestoreFault& f = faults.restore_at;
        return f.phase == phase && (f.index < 0 || f.index == index);
    };
    if (!dir_.valid())
        return bad("io_error", "the preset store is not open");

    const std::string txn = control::random_hex(8);
    std::vector<std::string> staged_names;
    const auto unstage = [&] {
        for (const std::string& n : staged_names)
            static_cast<void>(::unlinkat(dir_.get(), n.c_str(), 0));
        staged_names.clear();
    };

    RestorePlan plan;
    LibraryScan scan;
    {
        // ---- A, B under the shared lock: readers continue, writers wait.
        control::DirLock shared;
        if (OpResult r = lock_shared(shared, reader_wait_); !r.ok)
            return bad(r.code, r.message);
        if (restore_pending())
            return bad("busy", "an interrupted restore must be recovered first (ciayn-presets recover)");
        if (OpResult r = scan_u(scan); !r.ok)
            return bad(r.code, r.message);
        plan = detail::restore_against(scan, backup, options);
        if (plan_out != nullptr)
            *plan_out = plan;
        res.startup_before = plan.startup_before;
        if (!expected_fingerprint.empty() && plan.fingerprint != expected_fingerprint)
            return bad("conflict", "the preset library changed since the preview; review the restore again");

        // A. Safety snapshot of the current library.
        if (plan.needs_snapshot) {
            if (cancel_requested(Stage::snapshot, 0, 1)) {
                res.cancelled = true;
                return bad("cancelled", "cancelled; nothing was changed");
            }
            if (::mkdirat(dir_.get(), snapshot_dir, 0700) != 0 && errno != EEXIST)
                return bad("io_error", std::string("creating the snapshot directory: ") + std::strerror(errno));
            control::Fd sd(::openat(dir_.get(), snapshot_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            struct stat st {};
            if (!sd.valid() || ::fstat(sd.get(), &st) != 0 || st.st_uid != identity_.euid || (st.st_mode & 0077) != 0)
                return bad("insecure_path", "the snapshot directory " + path_ + "/" + snapshot_dir
                                                + " is not a private directory owned by you");
            std::string error;
            if (fault('A'))
                return bad("io_error", "injected fault: snapshot");
            // The name has one-second resolution and a short random suffix:
            // several restores within one second could pick a name that is
            // already taken (M20 P0: 1 in 200 runs of restore_test (d)).
            // create_new never overwrites, so pick another suffix then.
            const std::string bytes = serialize_backup(backup_of(scan));
            std::string name;
            bool written = false;
            for (int attempt = 0; attempt < 16 && !written; ++attempt) {
                name = attempt < faults.snapshot_name_taken
                           ? std::string("pre-restore-taken.ciayn-backup")
                           : "pre-restore-" + compact_utc() + "-" + control::random_hex(2) + ".ciayn-backup";
                bool exists = false;
                error.clear();
                written = control::write_atomic(sd.get(), name, bytes, control::WriteMode::create_new, error, &exists);
                if (!written && !exists)
                    break;
            }
            if (!written)
                return bad("io_error", "writing the safety snapshot failed: " + error);
            res.snapshot = path_ + "/" + snapshot_dir + "/" + name;
            report(Stage::snapshot, 1, 1);
        }

        // B. Stage every new content.
        std::vector<const RestoreItem*> to_stage;
        for (const RestoreItem& it : plan.items)
            if (!it.bytes.empty() || it.action == "add" || it.action == "add_readonly" || it.action == "replace"
                || it.action == "keep_both")
                to_stage.push_back(&it);
        for (std::size_t k = 0; k < to_stage.size(); ++k) {
            if (cancel_requested(Stage::staging, k, to_stage.size())) {
                unstage();
                res.cancelled = true;
                return bad("cancelled", "cancelled; nothing was changed");
            }
            const std::string n = staged(txn, to_stage[k]->final_id, "new");
            std::string error;
            if (fault('B', static_cast<int>(k))) {
                if (faults.restore_at.crash)
                    return bad("io_error", "injected crash: staging");
                unstage();
                return bad("io_error", "injected fault: staging");
            }
            if (!control::write_atomic(dir_.get(), n, to_stage[k]->bytes, control::WriteMode::create_new, error)) {
                unstage();
                return bad("io_error", "staging failed: " + error);
            }
            staged_names.push_back(n);
            if (faults.fsync_delay_ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(faults.fsync_delay_ms));
        }
        report(Stage::staging, to_stage.size(), to_stage.size());
    }

    // ---- C–J under the exclusive lock: readers wait (or report busy).
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok) {
        unstage();
        return bad(r.code, r.message);
    }
    std::string recovered;
    if (OpResult r = recover_u(&recovered); !r.ok) {
        unstage();
        return bad(r.code, r.message);
    }
    res.recovered_earlier = !recovered.empty();
    LibraryScan now;
    if (OpResult r = scan_u(now); !r.ok || fingerprint_of(now) != plan.fingerprint || fault('C')) {
        unstage();
        return bad("conflict", "the preset library changed during the restore; nothing was changed");
    }

    Journal j;
    j.txn = txn;
    j.state = "prepared";
    j.old_explicit = now.startup_result == control::ReadResult::ok;
    {
        Selection cur;
        bool ex = false;
        if (startup_u(cur, &ex).ok)
            j.old_startup = cur.text();
        j.old_explicit = ex;
    }
    j.new_startup = plan.startup_after;
    for (const RestoreItem& it : plan.items) {
        if (it.action == "add" || it.action == "add_readonly" || it.action == "keep_both")
            j.create.push_back(it.final_id);
        else if (it.action == "replace")
            j.replace.push_back(it.final_id);
        else if (it.action == "remove")
            j.remove.push_back(it.id);
    }
    std::map<std::string, std::string> local_bytes;
    for (const RawFile& f : now.files)
        if (f.result == control::ReadResult::ok)
            local_bytes[f.id] = f.bytes;

    // From here on: an error rolls back in process; a crash leaves the
    // journal for the next writer.
    const auto crash_or_rollback = [&](char phase, const std::string& why) {
        if (faults.restore_at.crash && faults.restore_at.phase == phase)
            return bad("io_error", "injected crash: " + why);
        const RestoreFault saved = faults.restore_at;
        faults.restore_at = {};
        const OpResult rb = recover_u();
        faults.restore_at = saved;
        unstage();
        return bad("io_error", why + (rb.ok ? "; the library was rolled back unchanged"
                                            : "; rolling back failed too (" + rb.message
                                                  + "): the next change or 'ciayn-presets recover' retries"));
    };
    std::string error;
    // D. Journal.
    if (fault('D'))
        return faults.restore_at.crash ? bad("io_error", "injected crash: journal") : (unstage(), bad("io_error", "injected fault: journal"));
    if (!control::write_atomic(dir_.get(), journal_name, serialize_journal(j), control::WriteMode::replace, error)) {
        unstage();
        return bad("io_error", "writing the restore journal failed: " + error);
    }
    // E. Originals of replaced / removed files.
    {
        std::size_t k = 0;
        for (const auto* list : {&j.replace, &j.remove}) {
            for (const std::string& id : *list) {
                if (fault('E', static_cast<int>(k)))
                    return crash_or_rollback('E', "injected fault: saving originals");
                if (!control::write_atomic(dir_.get(), staged(txn, id, "orig"), local_bytes[id],
                                           control::WriteMode::create_new, error))
                    return crash_or_rollback('E', "saving the original of " + id + " failed: " + error);
                ++k;
            }
        }
        j.state = "applying";
        if (!control::write_atomic(dir_.get(), journal_name, serialize_journal(j), control::WriteMode::replace, error))
            return crash_or_rollback('E', "updating the restore journal failed: " + error);
    }
    // F. Safe startup.
    if (const auto cur = parse_selection(j.old_startup);
        cur && cur->kind == "custom" && (contains(j.replace, cur->name) || contains(j.remove, cur->name))) {
        if (fault('F'))
            return crash_or_rollback('F', "injected fault: safe startup");
        if (!control::write_atomic(dir_.get(), startup_name, serialize_startup({"factory", "neutral"}),
                                   control::WriteMode::replace, error))
            return crash_or_rollback('F', "resetting the startup selection failed: " + error);
    }
    // G. Apply.
    {
        std::size_t k = 0;
        const std::size_t total = j.create.size() + j.replace.size() + j.remove.size();
        for (const std::string& id : j.create) {
            report(Stage::applying, k, total);
            if (fault('G', static_cast<int>(k++)))
                return crash_or_rollback('G', "injected fault: apply");
            if (::renameat2(dir_.get(), staged(txn, id, "new").c_str(), dir_.get(), (id + ".json").c_str(),
                            RENAME_NOREPLACE)
                != 0)
                return crash_or_rollback('G', "creating " + id + " failed: " + std::strerror(errno));
            ++res.written;
        }
        for (const std::string& id : j.replace) {
            report(Stage::applying, k, total);
            if (fault('G', static_cast<int>(k++)))
                return crash_or_rollback('G', "injected fault: apply");
            if (::renameat(dir_.get(), staged(txn, id, "new").c_str(), dir_.get(), (id + ".json").c_str()) != 0)
                return crash_or_rollback('G', "replacing " + id + " failed: " + std::strerror(errno));
            ++res.written;
        }
        for (const std::string& id : j.remove) {
            report(Stage::applying, k, total);
            if (fault('G', static_cast<int>(k++)))
                return crash_or_rollback('G', "injected fault: apply");
            if (::unlinkat(dir_.get(), (id + ".json").c_str(), 0) != 0 && errno != ENOENT)
                return crash_or_rollback('G', "removing " + id + " failed: " + std::strerror(errno));
            ++res.removed;
        }
        if (::fsync(dir_.get()) != 0)
            return crash_or_rollback('G', std::string("syncing the preset directory failed: ") + std::strerror(errno));
        report(Stage::applying, total, total);
    }
    // H. Final startup.
    {
        Selection cur;
        bool ex = false;
        static_cast<void>(startup_u(cur, &ex));
        if (fault('H'))
            return crash_or_rollback('H', "injected fault: final startup");
        if ((cur.text() != j.new_startup || (!ex && j.new_startup != "neutral"))
            && !control::write_atomic(dir_.get(), startup_name, serialize_startup(*parse_selection(j.new_startup)),
                                      control::WriteMode::replace, error))
            return crash_or_rollback('H', "writing the startup selection failed: " + error);
    }
    // I. Commit point.
    if (fault('I'))
        return crash_or_rollback('I', "injected fault: commit");
    j.state = "committed";
    if (!control::write_atomic(dir_.get(), journal_name, serialize_journal(j), control::WriteMode::replace, error))
        return crash_or_rollback('I', "committing the restore failed: " + error);
    // J. Cleanup (a crash here is completed by recovery).
    report(Stage::cleanup, 0, 1);
    if (fault('J') && faults.restore_at.crash)
        return bad("io_error", "injected crash: cleanup");
    static_cast<void>(recover_u());
    if (::mkdirat(dir_.get(), snapshot_dir, 0700) == 0 || errno == EEXIST) {
        control::Fd sd(::openat(dir_.get(), snapshot_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (sd.valid()) {
            std::vector<std::string> snaps = names_with_prefix(sd.get(), "pre-restore-");
            while (snaps.size() > snapshots_kept) {
                static_cast<void>(::unlinkat(sd.get(), snaps.front().c_str(), 0));
                snaps.erase(snaps.begin());
            }
        }
    }
    report(Stage::cleanup, 1, 1);
    res.startup_after = j.new_startup;
    res.exact = plan.exact;
    return res;
}

} // namespace ciayn::presets
