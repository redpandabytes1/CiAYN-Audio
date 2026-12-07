// SPDX-License-Identifier: GPL-3.0-or-later
// Restore transaction (M18 §4): merge and replace, invalid entries
// preserved read-only, omissions and "exact", startup rules, an error and a
// crash at every phase with recovery (also crashing during recovery),
// cancellation, and readers during restores (logical pre-restore view and
// concurrent resolution).

#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/backup.hpp>

#include "test_check.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

namespace json = ciayn::control::json;
namespace fs = std::filesystem;
using namespace ciayn::presets;
using ciayn::test::check;

std::string base;
int counter = 0;

std::string fresh_dir()
{
    const std::string d = base + "/lib" + std::to_string(++counter);
    fs::create_directories(d);
    ::chmod(d.c_str(), 0700);
    return d;
}

std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void spit(const std::string& path, const std::string& data)
{
    std::ofstream f(path, std::ios::binary);
    f << data;
    f.close();
    ::chmod(path.c_str(), 0600);
}

// The library's logical content: preset-named files' bytes and the startup selection.
struct State {
    std::map<std::string, std::string> files;
    std::string startup;
    bool operator==(const State& o) const { return files == o.files && startup == o.startup; }
};

State state_of(const std::string& dir)
{
    State s;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string n = e.path().filename().string();
        if (n.size() == 37 && n.compare(32, 5, ".json") == 0 && valid_id(n.substr(0, 32)))
            s.files[n] = fs::is_symlink(e.symlink_status()) ? "<symlink>" : slurp(e.path());
    }
    PresetStore st;
    static_cast<void>(st.open(dir, false));
    Selection sel;
    static_cast<void>(st.startup(sel));
    s.startup = sel.text();
    return s;
}

int staging_files(const std::string& dir)
{
    int n = 0;
    for (const auto& e : fs::directory_iterator(dir))
        n += e.path().filename().string().rfind(".restore-", 0) == 0;
    return n;
}

// The invariant: every preset-named file is complete (its bytes are one of
// the known versions) and startup names an existing file.
bool invariant(const std::string& dir, const State& a, const State& b)
{
    const State s = state_of(dir);
    for (const auto& [n, bytes] : s.files) {
        const auto ia = a.files.find(n);
        const auto ib = b.files.find(n);
        if (!((ia != a.files.end() && ia->second == bytes) || (ib != b.files.end() && ib->second == bytes)))
            return false;
    }
    const auto sel = parse_selection(s.startup);
    return sel && (sel->kind == "factory" || s.files.count(sel->name + ".json") != 0);
}

void copy_lib(const std::string& from, const std::string& to)
{
    for (const auto& e : fs::directory_iterator(from)) {
        const std::string n = e.path().filename().string();
        if (n == ".lock" || n == "snapshots" || n.rfind(".restore-", 0) == 0)
            continue;
        if (fs::is_symlink(e.symlink_status()))
            fs::copy_symlink(e.path(), to + "/" + n);
        else
            spit(to + "/" + n, slurp(e.path()));
    }
}

ciayn::control::ChainConfig cfg(double ceiling)
{
    auto c = *factory_config("demo");
    c.limiter.ceiling_db = ceiling;
    return c;
}

std::string with_ceiling(const std::string& bytes, double ceiling)
{
    Preset p;
    static_cast<void>(parse_preset(bytes, "", p));
    p.config.limiter.ceiling_db = ceiling;
    ++p.revision;
    return serialize(p);
}

// Old library: A, B (startup), C, an invalid file. New library: A and B
// changed, C gone, D new (startup), a second invalid file.
struct Fixture {
    std::string old_dir, new_dir;
    Preset a, b, c, d;
    std::string inv1, inv2;
    Backup old_backup, new_backup;
    State old_state, new_state;
};

Fixture fixture()
{
    Fixture f;
    f.old_dir = fresh_dir();
    PresetStore s;
    static_cast<void>(s.open(f.old_dir, false));
    static_cast<void>(s.create("Alpha", "", cfg(-2), {}, 0, f.a));
    static_cast<void>(s.create("Bravo", "", cfg(-4), {}, 0, f.b));
    static_cast<void>(s.create("Charlie", "", cfg(-6), {}, 0, f.c));
    static_cast<void>(s.set_startup("custom:" + f.b.id));
    f.inv1 = new_id();
    spit(f.old_dir + "/" + f.inv1 + ".json", "{ not json");
    std::string text;
    static_cast<void>(make_backup(s, text));
    f.old_backup = verify_backup(text).backup;
    f.old_state = state_of(f.old_dir);

    f.new_dir = fresh_dir();
    spit(f.new_dir + "/" + f.a.id + ".json", with_ceiling(slurp(f.old_dir + "/" + f.a.id + ".json"), -3));
    spit(f.new_dir + "/" + f.b.id + ".json", with_ceiling(slurp(f.old_dir + "/" + f.b.id + ".json"), -5));
    spit(f.new_dir + "/" + f.inv1 + ".json", "{ not json");
    PresetStore n;
    static_cast<void>(n.open(f.new_dir, false));
    static_cast<void>(n.create("Delta", "", cfg(-8), {}, 0, f.d));
    static_cast<void>(n.set_startup("custom:" + f.d.id));
    f.inv2 = new_id();
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(slurp(f.new_dir + "/" + f.d.id + ".json"), doc, e));
    doc.set("id", f.inv2);
    doc.set("name", "Future");
    doc.set("schema_version", 9);
    spit(f.new_dir + "/" + f.inv2 + ".json", doc.dump());
    static_cast<void>(make_backup(n, text));
    f.new_backup = verify_backup(text).backup;
    f.new_state = state_of(f.new_dir);
    return f;
}

RestoreOptions replace_opts()
{
    RestoreOptions o;
    o.mode = RestoreMode::replace;
    return o;
}

void replace_and_merge(const Fixture& f)
{
    // Replace: the library becomes the backup exactly.
    const std::string d = fresh_dir();
    copy_lib(f.old_dir, d);
    PresetStore s;
    static_cast<void>(s.open(d, false));
    RestorePlan plan;
    const RestoreResult r = s.restore(f.new_backup, replace_opts(), {}, {}, &plan);
    check(r.ok && r.exact && state_of(d) == f.new_state && staging_files(d) == 0,
          "replace: the library equals the backup (ids, bytes, startup); exact; no staging files left");
    check(!fs::exists(d + "/" + f.c.id + ".json") && r.removed == 1, "replace: local-only preset removed");
    check(!r.snapshot.empty() && verify_backup(slurp(r.snapshot)).ok, "replace: a verifiable safety snapshot");
    // Invalid / incompatible entries are back byte-for-byte and stay unloadable.
    Preset x;
    check(slurp(d + "/" + f.inv2 + ".json") == f.new_state.files.at(f.inv2 + ".json")
              && s.read(f.inv2, x).code == "incompatible" && s.read(f.inv1, x).code == "invalid_value"
              && !s.set_startup("custom:" + f.inv2).ok,
          "invalid and incompatible entries restored byte-exact, read-only (cannot be read or made startup)");
    std::vector<Entry> entries;
    static_cast<void>(s.list(entries));
    int unloadable = 0;
    for (const auto& e : entries)
        unloadable += e.status == Status::invalid || e.status == Status::incompatible;
    check(unloadable == 2, "listed as invalid / incompatible");
    check(s.resolve("custom:" + f.inv2).loaded == "neutral", "resolve refuses a restored incompatible entry");
    // Restoring the snapshot gives the original library back.
    const VerifyResult snap = verify_backup(slurp(r.snapshot));
    const RestoreResult back = s.restore(snap.backup, replace_opts(), {}, {});
    check(back.ok && back.exact && state_of(d) == f.old_state, "restoring the snapshot gives the old library back");

    // Merge (keep-local): the old library keeps everything, gains D and the
    // second invalid file; A and B are listed as conflicts kept local.
    const std::string m = fresh_dir();
    copy_lib(f.old_dir, m);
    PresetStore ms;
    static_cast<void>(ms.open(m, false));
    const RestoreResult mr = ms.restore(f.new_backup, {}, {}, {}, &plan);
    const State st = state_of(m);
    check(mr.ok && !mr.exact && st.files.at(f.a.id + ".json") == f.old_state.files.at(f.a.id + ".json")
              && st.files.count(f.c.id + ".json") == 1 && st.files.count(f.d.id + ".json") == 1
              && st.files.count(f.inv2 + ".json") == 1 && st.startup == "custom:" + f.b.id && mr.snapshot.empty(),
          "merge keep-local: existing presets kept, new ones added, startup kept, no snapshot needed");
    check(plan.omitted().size() == 2, "merge keep-local: both conflicts listed as omitted");
    // An identical merge again writes nothing.
    const RestoreResult again = ms.restore(f.new_backup, {}, {}, {}, &plan);
    check(again.ok && again.written == 0 && state_of(m) == st, "already present: nothing written");
    // keep-both: copies with new ids; startup from the backup.
    RestoreOptions both;
    both.on_conflict = ConflictPolicy::keep_both;
    both.startup = StartupPolicy::backup;
    const RestoreResult br = ms.restore(f.old_backup, both, {}, {}, &plan);
    check(br.ok && state_of(m).startup == "custom:" + f.b.id && plan.count("already_present") >= 3,
          "merge keep-both with the backup's startup");
    // use-backup in merge replaces (with a snapshot).
    RestoreOptions use;
    use.on_conflict = ConflictPolicy::use_backup;
    const RestoreResult ur = ms.restore(f.new_backup, use, {}, {}, &plan);
    check(ur.ok && !ur.snapshot.empty() && state_of(m).files.at(f.a.id + ".json") == f.new_state.files.at(f.a.id + ".json"),
          "merge use-backup: conflicts overwritten after a snapshot");
}

void omissions_and_startup(const Fixture& f)
{
    // A backup with an excluded (symlinked) file never claims exact.
    const std::string src = fresh_dir();
    copy_lib(f.old_dir, src);
    const std::string sym = new_id();
    static_cast<void>(::symlink((src + "/" + f.a.id + ".json").c_str(), (src + "/" + sym + ".json").c_str()));
    PresetStore s;
    static_cast<void>(s.open(src, false));
    std::string text;
    static_cast<void>(make_backup(s, text));
    const Backup bk = verify_backup(text).backup;
    const std::string d = fresh_dir();
    PresetStore t;
    static_cast<void>(t.open(d, false));
    RestorePlan plan;
    const RestoreResult r = t.restore(bk, replace_opts(), {}, {}, &plan);
    bool listed = false;
    for (const auto* o : plan.omitted())
        listed = listed || (o->id == sym && o->reason == "excluded_at_backup");
    check(r.ok && !r.exact && listed && !fs::exists(d + "/" + sym + ".json"),
          "excluded file: stays omitted, listed with its reason, never 'exact'");
    // A local unsafe file is not managed: untouched, reported, not exact.
    static_cast<void>(::symlink("/nonexistent", (d + "/" + new_id() + ".json").c_str()));
    const RestoreResult r2 = t.restore(f.old_backup, replace_opts(), {}, {}, &plan);
    check(r2.ok && !r2.exact && !plan.not_managed.empty(), "local unsafe file: not managed, reported, not exact");

    // The backup's startup names an invalid entry: neutral, with a warning.
    Backup weird = f.old_backup;
    weird.startup = "custom:" + f.inv1;
    weird.startup_explicit = true;
    const std::string e = fresh_dir();
    PresetStore es;
    static_cast<void>(es.open(e, false));
    const RestoreResult r3 = es.restore(weird, replace_opts(), {}, {}, &plan);
    check(r3.ok && state_of(e).startup == "neutral" && !plan.warnings.empty() && !r3.exact,
          "startup naming an invalid entry: neutral, warned");
    // Fingerprint changed between preview and restore.
    RestorePlan preview;
    static_cast<void>(plan_restore(es, f.new_backup, replace_opts(), preview));
    Preset p;
    static_cast<void>(es.create("Sneaky", "", cfg(-1), {}, 0, p));
    const State before = state_of(e);
    const RestoreResult r4 = es.restore(f.new_backup, replace_opts(), preview.fingerprint, {});
    check(!r4.ok && r4.code == "conflict" && state_of(e) == before, "library changed after the preview: refused, unchanged");
}

void fault_matrix(const Fixture& f)
{
    struct Case {
        char phase;
        int index;
    };
    std::vector<Case> cases = {{'A', -1}, {'C', -1}, {'D', -1}, {'F', -1}, {'H', -1}, {'I', -1}, {'J', -1}};
    for (int k = 0; k < 4; ++k)
        cases.push_back({'B', k});
    for (int k = 0; k < 3; ++k)
        cases.push_back({'E', k});
    for (int k = 0; k < 5; ++k)
        cases.push_back({'G', k});
    int error_ok = 0, crash_ok = 0, recrash_ok = 0, total = 0;
    std::string failures;
    for (const Case& c : cases) {
        for (const bool crash : {false, true}) {
            if (c.phase == 'J' && !crash)
                continue;   // cleanup errors are ignored (the restore is committed)
            ++total;
            const std::string d = fresh_dir();
            copy_lib(f.old_dir, d);
            PresetStore s;
            static_cast<void>(s.open(d, false));
            s.faults.restore_at = {c.phase, c.index, crash};
            const RestoreResult r = s.restore(f.new_backup, replace_opts(), {}, {});
            const std::string label = std::string(1, c.phase) + std::to_string(c.index) + (crash ? " crash" : " error");
            if (!crash) {
                const bool good = !r.ok && state_of(d) == f.old_state && staging_files(d) == 0;
                error_ok += good;
                if (!good)
                    failures += " " + label;
                continue;
            }
            const bool inv = invariant(d, f.old_state, f.new_state);
            // Recovery by another process, possibly dying part-way once.
            const bool after_commit = c.phase == 'J';
            const State expect = after_commit ? f.new_state : f.old_state;
            PresetStore rec;
            static_cast<void>(rec.open(d, false));
            if (c.phase == 'G') {
                rec.faults.recovery_crash_after = 2;
                static_cast<void>(rec.recover_pending());
                const bool still = invariant(d, f.old_state, f.new_state);
                rec.faults.recovery_crash_after = 0;
                std::string what;
                const bool again = rec.recover_pending(&what).ok && state_of(d) == expect && staging_files(d) == 0;
                recrash_ok += still && again;
                if (!(still && again))
                    failures += " " + label + "(recovery crash)";
            }
            std::string what;
            const bool good = !r.ok && inv && rec.recover_pending(&what).ok && state_of(d) == expect
                              && staging_files(d) <= (c.phase <= 'D' ? 4 : 0) && !rec.restore_pending();
            crash_ok += good;
            if (!good)
                failures += " " + label;
        }
    }
    check(failures.empty(), ("fault matrix (" + std::to_string(total) + " cases: " + std::to_string(error_ok)
                             + " errors rolled back in process, " + std::to_string(crash_ok)
                             + " crashes recovered, " + std::to_string(recrash_ok)
                             + " recoveries that crashed recovered again)" + (failures.empty() ? "" : "; failed:" + failures))
                                .c_str());

    // Orphaned staging files (a crash in A/B): kept while fresh, removed when old.
    const std::string d = fresh_dir();
    copy_lib(f.old_dir, d);
    PresetStore s;
    static_cast<void>(s.open(d, false));
    s.faults.restore_at = {'B', 2, true};
    static_cast<void>(s.restore(f.new_backup, replace_opts(), {}, {}));
    const int orphans = staging_files(d);
    s.faults = {};
    static_cast<void>(s.recover_pending());
    const bool kept = staging_files(d) == orphans && orphans > 0;
    for (const auto& e : fs::directory_iterator(d))
        if (e.path().filename().string().rfind(".restore-", 0) == 0) {
            const struct timespec old[2] = {{1000000000, 0}, {1000000000, 0}};
            ::utimensat(AT_FDCWD, e.path().c_str(), old, AT_SYMLINK_NOFOLLOW);
        }
    static_cast<void>(s.recover_pending());
    check(kept && staging_files(d) == 0 && state_of(d) == f.old_state,
          "orphaned staging files: fresh ones kept, old ones removed; library unchanged");
}

void cancellation(const Fixture& f)
{
    const std::string d = fresh_dir();
    copy_lib(f.old_dir, d);
    PresetStore s;
    static_cast<void>(s.open(d, false));
    const RestoreResult r = s.restore(f.new_backup, replace_opts(), {}, [](Stage st, std::size_t done, std::size_t) {
        return !(st == Stage::staging && done == 2);
    });
    check(!r.ok && r.cancelled && state_of(d) == f.old_state && staging_files(d) == 0,
          "cancel during staging: library unchanged, staged files removed");
    const RestoreResult r2 = s.restore(f.old_backup, replace_opts(), {}, {});
    static_cast<void>(r2);
    const RestoreResult r3 = s.restore(f.new_backup, replace_opts(), {}, [](Stage st, std::size_t, std::size_t) {
        return st != Stage::applying && st != Stage::cleanup;
    });
    check(r3.ok && !r3.cancelled && state_of(d) == f.new_state,
          "a cancel request after the exclusive phase began is ignored: the restore completes");
}

void readers(const Fixture& f)
{
    // (c) A crash mid-apply, no lock held: resolve sees the pre-restore
    // library through the journal, writes nothing.
    const std::string d = fresh_dir();
    copy_lib(f.old_dir, d);
    PresetStore s;
    static_cast<void>(s.open(d, false));
    s.faults.restore_at = {'G', 3, true};
    static_cast<void>(s.restore(f.new_backup, replace_opts(), {}, {}));
    std::map<std::string, std::string> raw;
    for (const auto& e : fs::directory_iterator(d))
        if (fs::is_regular_file(e.symlink_status()) && e.path().filename() != ".lock")
            raw[e.path().filename().string()] = slurp(e.path());
    PresetStore engine;
    static_cast<void>(engine.open(d, false));
    const Resolved res = engine.resolve("startup");
    std::map<std::string, std::string> raw_after;
    for (const auto& e : fs::directory_iterator(d))
        if (fs::is_regular_file(e.symlink_status()) && e.path().filename() != ".lock")
            raw_after[e.path().filename().string()] = slurp(e.path());
    check(engine.restore_pending() && res.custom && res.preset.id == f.b.id && res.config.limiter.ceiling_db == -4.0
              && raw == raw_after,
          "(c) interrupted restore: resolve returns the pre-restore startup preset, writes nothing");
    check(engine.resolve("custom:" + f.d.id).loaded == "neutral" && engine.resolve("custom:" + f.a.id).config.limiter.ceiling_db == -2.0,
          "(c) logical view: created presets absent, replaced ones as before");

    // (d) Concurrent resolution during repeated restores.
    const std::string c = fresh_dir();
    copy_lib(f.old_dir, c);
    PresetStore w;
    static_cast<void>(w.open(c, false));
    std::atomic<bool> stop{false};
    std::atomic<int> old_seen{0}, new_seen{0}, bad{0}, busy{0};
    // Handshake (M20 P0): under parallel load the reader thread could stay
    // descheduled through the whole burst of restores and never see the new
    // library. The writer publishes the number of completed restores
    // (`epoch`); the reader records the epoch read at the START of each
    // resolve once that resolve finished (`observed`). After each restore the
    // writer waits until a resolve that started after it has finished. The
    // reader polls continuously, so resolves still overlap the restores.
    std::atomic<int> epoch{0}, observed{0};
    std::atomic<bool> writing{false};                    // a restore is running
    std::atomic<int> observed_new{0}, observed_old{0}, mismatch{0};   // resolves started after a restore to new / old
    std::thread reader([&] {
        PresetStore mine;
        static_cast<void>(mine.open(c, false));
        while (!stop.load()) {
            const bool w0 = writing.load();
            const int e = epoch.load();
            const Resolved r = mine.resolve("startup", std::chrono::milliseconds(2000));
            const bool is_old = !r.busy && r.custom && r.preset.id == f.b.id && r.config.limiter.ceiling_db == -4.0;
            const bool is_new = !r.busy && r.custom && r.preset.id == f.d.id && r.config.limiter.ceiling_db == -8.0;
            if (r.busy)
                busy.fetch_add(1);
            else if (is_old)
                old_seen.fetch_add(1);
            else if (is_new)
                new_seen.fetch_add(1);
            else
                bad.fetch_add(1);
            // No restore ran during this resolve: it must show restore e's library.
            if (e > 0 && !w0 && !writing.load() && e == epoch.load()) {
                (e % 2 == 1 ? (is_new ? observed_new : mismatch) : (is_old ? observed_old : mismatch)).fetch_add(1);
                if (e > observed.load())
                    observed.store(e);   // only a resolve that saw restore e alone counts
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });
    int failed = 0;
    int unobserved = 0;    // restores not followed by a resolve within 5 s
    int wrong_state = 0;   // restores reported ok whose library is not the intended one
    std::string first_error;
    for (int i = 0; i < 40; ++i) {
        const bool to_new = i % 2 == 0;
        writing.store(true);
        const RestoreResult r = w.restore(to_new ? f.new_backup : f.old_backup, replace_opts(), {}, {});
        if (!r.ok) {
            ++failed;
            if (first_error.empty())
                first_error = "restore " + std::to_string(i) + ": " + r.code + " " + r.message;
        } else if (state_of(c) != (to_new ? f.new_state : f.old_state)) {
            ++wrong_state;
        }
        epoch.store(i + 1);
        writing.store(false);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (observed.load() < i + 1 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        unobserved += observed.load() < i + 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    stop.store(true);
    reader.join();
    check(unobserved == 0 && mismatch.load() == 0 && observed_new.load() >= 20 && observed_old.load() >= 20,
          ("(d) every restored library was resolved at least once after its restore: new "
           + std::to_string(observed_new.load()) + "x, old " + std::to_string(observed_old.load())
           + "x; unobserved restores " + std::to_string(unobserved) + ", stale or foreign "
           + std::to_string(mismatch.load())).c_str());
    check(failed == 0 && wrong_state == 0 && bad.load() == 0 && busy.load() == 0 && old_seen.load() > 0
              && new_seen.load() > 0,
          ("(d) 40 restores while resolving: old (" + std::to_string(old_seen.load()) + "x) or new ("
           + std::to_string(new_seen.load()) + "x) startup preset, complete; never anything else ("
           + std::to_string(bad.load()) + "); failed " + std::to_string(failed) + ", wrong state "
           + std::to_string(wrong_state) + ", busy " + std::to_string(busy.load())
           + (first_error.empty() ? std::string() : " [" + first_error + "]"))
              .c_str());
    int snaps = 0;
    for (const auto& e : fs::directory_iterator(c + "/snapshots"))
        snaps += e.path().extension() == ".ciayn-backup";
    check(snaps == 5, "the 5 newest safety snapshots are kept");
}

} // namespace

void snapshot_name_taken(const Fixture& f)
{
    // M20 P0: a safety-snapshot name already in use (several restores in
    // one second) is not an error: another name is chosen, the existing
    // snapshot is never overwritten.
    const std::string d = fresh_dir();
    copy_lib(f.old_dir, d);
    fs::create_directory(d + "/snapshots");
    fs::permissions(d + "/snapshots", fs::perms::owner_all, fs::perm_options::replace);
    const std::string taken = d + "/snapshots/pre-restore-taken.ciayn-backup";
    spit(taken, "an earlier snapshot");
    PresetStore s;
    static_cast<void>(s.open(d, false));
    s.faults.snapshot_name_taken = 3;
    const RestoreResult r = s.restore(f.new_backup, replace_opts(), {}, {});
    check(r.ok && state_of(d) == f.new_state && !r.snapshot.empty() && r.snapshot != taken
              && fs::exists(r.snapshot) && slurp(taken) == "an earlier snapshot",
          ("snapshot name already taken 3x: the restore completes with another name, the existing "
           "snapshot is kept (" + r.code + " " + r.message + ")").c_str());
    s.faults.snapshot_name_taken = 16;
    const State before = state_of(d);
    const RestoreResult r2 = s.restore(f.old_backup, replace_opts(), {}, {});
    check(!r2.ok && r2.code == "io_error" && state_of(d) == before && slurp(taken) == "an earlier snapshot",
          "no free snapshot name: the restore fails before changing anything");
}

int main()
{
    char tmpl[] = "/tmp/ciayn-restore-test-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr)
        return 2;
    base = tmpl;
    const Fixture f = fixture();
    check(f.old_backup.entries.size() == 4 && f.new_backup.entries.size() == 5, "fixture");
    replace_and_merge(f);
    omissions_and_startup(f);
    fault_matrix(f);
    cancellation(f);
    readers(f);
    snapshot_name_taken(f);
    std::error_code ec;
    fs::remove_all(base, ec);
    return ciayn::test::finish("preset restore");
}
