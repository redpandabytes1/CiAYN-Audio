// SPDX-License-Identifier: GPL-3.0-or-later
// User preset storage (M17): operations, conflicts, atomic writes with
// injected faults, hostile files, deletion of the active / startup preset
// and concurrent startup resolution. Everything happens in a private
// mkdtemp tree that is removed at the end.

#include <ciayn/control/param_json.hpp>
#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_store.hpp>
#include <ciayn/presets/startup.hpp>

#include "test_check.hpp"

#include <atomic>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

using ciayn::control::ChainConfig;
using ciayn::presets::Entry;
using ciayn::presets::Preset;
using ciayn::presets::PresetStore;
using ciayn::presets::Selection;
using ciayn::presets::Source;
using ciayn::presets::Status;
using ciayn::test::check;

std::string base;
int dir_counter = 0;

std::string fresh_dir()
{
    return base + "/conf" + std::to_string(++dir_counter) + "/CiAYN/presets";
}

std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool exists(const std::string& path)
{
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

int temp_files(const std::string& dir)
{
    int n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir))
        n += e.path().filename().string().find(".tmp-") != std::string::npos;
    return n;
}

ChainConfig demo()
{
    return *ciayn::presets::factory_config("demo");
}

// The invariant of §4a: startup.json never names a missing preset.
bool startup_not_dangling(const PresetStore& s)
{
    Selection sel;
    if (!s.startup(sel).ok)
        return false;
    if (sel.kind != "custom")
        return true;
    Preset p;
    return s.read(sel.name, p).ok;
}

void open_and_basics()
{
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path().parent_path());
    check(s.open(dir, true).ok, "open: creates the presets directory (and its CiAYN parent)");
    struct stat st {};
    check(::stat(dir.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700
              && ::stat(std::filesystem::path(dir).parent_path().c_str(), &st) == 0 && (st.st_mode & 0077) == 0,
          "presets directory and created parent are private (0700)");

    Preset a;
    auto r = s.create("Late night", "soft", demo(), Source{"factory", "demo", "", ""}, 48000, a);
    check(r.ok && a.revision == 1 && a.name == "Late night" && exists(dir + "/" + a.id + ".json"),
          "create: <id>.json written, revision 1");
    struct stat fst {};
    check(::stat((dir + "/" + a.id + ".json").c_str(), &fst) == 0 && (fst.st_mode & 0777) == 0600,
          "preset files are 0600");
    Preset dup;
    r = s.create("late NIGHT", "", demo(), {}, 0, dup);
    check(!r.ok && r.code == "exists", "create: duplicate name (case-insensitive) refused");
    r = s.create("Neutral", "", demo(), {}, 0, dup);
    check(!r.ok && r.code == "invalid_value", "create: reserved name refused");

    ChainConfig c = demo();
    c.limiter.ceiling_db = -6.0;
    Preset u;
    r = s.update(a.id, 1, c, u);
    check(r.ok && u.revision == 2 && u.config.limiter.ceiling_db == -6.0 && u.created == a.created,
          "update: values saved, revision 2, created time kept");
    const std::string before = slurp(dir + "/" + a.id + ".json");
    r = s.update(a.id, 1, demo(), u);
    check(!r.ok && r.code == "conflict" && slurp(dir + "/" + a.id + ".json") == before,
          "update with a stale revision: conflict, file untouched");
    Preset n;
    r = s.rename(a.id, 2, "Night", nullptr, n);
    check(r.ok && n.name == "Night" && n.revision == 3 && n.config.limiter.ceiling_db == -6.0,
          "rename: name changed, values kept, revision 3");
    Preset b;
    r = s.duplicate(a.id, "Night copy", b);
    check(r.ok && b.id != a.id && b.source.kind == "custom" && b.source.id == a.id
              && ciayn::control::same_config(b.config, n.config),
          "duplicate a custom preset: new id, same values, source recorded");
    Preset f;
    r = s.duplicate("neutral", "From neutral", f);
    check(r.ok && f.source.kind == "factory" && f.source.preset == "neutral", "duplicate a factory preset");
    check(!s.update("demo", 1, demo(), u).ok && s.update("demo", 1, demo(), u).code == "factory_immutable"
              && s.rename("neutral", 1, "x", nullptr, u).code == "factory_immutable"
              && s.remove("demo", 0, "").code == "factory_immutable",
          "factory presets: update, rename and delete refused (factory_immutable)");
    const auto entries = s.list();
    check(entries.size() == 3 && entries[0].preset.name == "From neutral" && entries[1].preset.name == "Night"
              && entries[2].preset.name == "Night copy",
          "list: 3 custom presets, sorted by name");
    Preset x;
    check(s.read("../" + a.id, x).code == "invalid_value" && s.read(ciayn::presets::new_id(), x).code == "not_found",
          "read: path-like id refused, unknown id not_found");

    // create never overwrites (the primitive itself).
    std::string error;
    bool taken = false;
    check(!ciayn::control::write_atomic(s.dir_fd(), a.id + ".json", "x", ciayn::control::WriteMode::create_new,
                                        error, &taken)
              && taken && s.read(a.id, x).ok,
          "write_atomic(create_new) refuses an existing name; file intact");
}

void atomic_write_faults()
{
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    static_cast<void>(s.open(dir, true));
    Preset a;
    static_cast<void>(s.create("Base", "", demo(), {}, 0, a));
    const std::string path = dir + "/" + a.id + ".json";
    std::uint64_t rev = a.revision;
    for (int step = 1; step <= 3; ++step) {
        for (bool crash : {false, true}) {
            const std::string old_text = slurp(path);
            ChainConfig c = demo();
            c.limiter.ceiling_db = -1.0 - step - (crash ? 0.5 : 0.0);
            s.faults.preset_write = {step, crash};
            Preset out;
            const auto r = s.update(a.id, rev, c, out);
            s.faults.preset_write = {};
            Preset now;
            const bool readable = s.read(a.id, now).ok;
            const bool old_kept = slurp(path) == old_text;
            const bool new_in = readable && now.config.limiter.ceiling_db == c.limiter.ceiling_db;
            const bool expect_new = step == 3;   // renamed before the fault
            const std::string name = "update, fault after step " + std::to_string(step)
                + (crash ? " (crash)" : " (error)") + ": " + (expect_new ? "new" : "old")
                + " complete file, never partial";
            check(!r.ok && readable && (expect_new ? new_in : old_kept) && s.list().size() == 1, name.c_str());
            rev = now.revision;
        }
    }
    check(temp_files(dir) == 2, "crashes left 2 temporary files (ignored by list)");
    ciayn::control::remove_stale_temps(s.dir_fd(), std::chrono::seconds(0));
    check(temp_files(dir) == 0 && s.list().size() == 1, "stale temporary files cleaned");

    // Crash while creating: no preset appears.
    s.faults.preset_write = {2, true};
    Preset out;
    const auto r = s.create("Never", "", demo(), {}, 0, out);
    s.faults.preset_write = {};
    check(!r.ok && s.list().size() == 1, "create interrupted before the rename: no preset appears");
}

void hostile_files()
{
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    static_cast<void>(s.open(dir, true));
    Preset a;
    static_cast<void>(s.create("Real", "", demo(), {}, 0, a));
    const std::string target = dir + "/" + a.id + ".json";

    const std::string sym = ciayn::presets::new_id();
    static_cast<void>(::symlink(target.c_str(), (dir + "/" + sym + ".json").c_str()));
    const std::string hard = ciayn::presets::new_id();
    Preset h;
    static_cast<void>(s.create("Hard", "", demo(), {}, 0, h));
    static_cast<void>(::link((dir + "/" + h.id + ".json").c_str(), (base + "/hardlink-" + h.id).c_str()));
    const std::string fifo = ciayn::presets::new_id();
    static_cast<void>(::mkfifo((dir + "/" + fifo + ".json").c_str(), 0600));
    const std::string big = ciayn::presets::new_id();
    {
        std::ofstream f(dir + "/" + big + ".json");
        f << std::string(70 * 1024, ' ');
    }
    const std::string junk = ciayn::presets::new_id();
    {
        std::ofstream f(dir + "/" + junk + ".json");
        f << "{ not json";
    }
    { std::ofstream f(dir + "/notes.txt"); f << "ignored"; }

    int ok = 0, invalid = 0;
    std::string why;
    for (const Entry& e : s.list()) {
        if (e.status == Status::ok)
            ++ok;
        else {
            ++invalid;
            why += e.error + "; ";
        }
    }
    check(ok == 1 && invalid == 5 && why.find("symbolic link") != std::string::npos
              && why.find("hard link") != std::string::npos && why.find("not a regular file") != std::string::npos
              && why.find("larger than") != std::string::npos && why.find("JSON") != std::string::npos,
          "symlink, hard link, FIFO, oversize and corrupt files are listed invalid with the reason (never followed)");
    Preset x;
    check(!s.read(sym, x).ok && !s.read(fifo, x).ok, "hostile files are never loaded");
    check(s.remove(junk, 0, "").deleted, "a corrupt preset can be deleted");

    // Insecure directories are refused.
    PresetStore t;
    const std::string gw = base + "/groupwritable";
    ::mkdir(gw.c_str(), 0700);
    ::chmod(gw.c_str(), 0770);
    check(!t.open(gw, false).ok, "group-writable preset directory refused");
    const std::string link = base + "/linkdir";
    static_cast<void>(::symlink(dir.c_str(), link.c_str()));
    check(!t.open(link, false).ok, "symlinked preset directory refused");
    check(!t.open("relative/dir", true).ok, "relative directory refused");
    static_cast<void>(hard);
}

void read_only_directory()
{
    if (::geteuid() == 0) {
        check(true, "read-only directory (skipped as root)");
        return;
    }
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    static_cast<void>(s.open(dir, true));
    Preset a;
    static_cast<void>(s.create("Before", "", demo(), {}, 0, a));
    ::chmod(dir.c_str(), 0500);
    Preset out;
    const auto r = s.create("Blocked", "", demo(), {}, 0, out);
    const auto u = s.update(a.id, a.revision, demo(), out);
    ::chmod(dir.c_str(), 0700);
    check(!r.ok && r.code == "io_error" && !r.message.empty() && !u.ok && temp_files(dir) == 0
              && s.list().size() == 1,
          "read-only directory: clear errors, no partial or temporary files");
}

void concurrent_writers()
{
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    PresetStore s;
    static_cast<void>(s.open(dir, true));
    Preset a;
    static_cast<void>(s.create("Shared", "", demo(), {}, 0, a));
    int conflicts = 0, oks = 0;
    for (int round = 0; round < 50; ++round) {
        Preset cur;
        static_cast<void>(s.read(a.id, cur));
        std::atomic<int> ok{0}, conflict{0};
        auto writer = [&](double ceiling) {
            PresetStore mine;
            static_cast<void>(mine.open(dir, false));
            ChainConfig c = demo();
            c.limiter.ceiling_db = ceiling;
            Preset out;
            const auto r = mine.update(a.id, cur.revision, c, out);
            (r.ok ? ok : conflict).fetch_add(1);
        };
        std::thread t1(writer, -2.0), t2(writer, -4.0);
        t1.join();
        t2.join();
        oks += ok.load();
        conflicts += conflict.load();
    }
    Preset end;
    static_cast<void>(s.read(a.id, end));
    check(oks == 50 && conflicts == 50 && end.revision == 51,
          "two writers with the same revision, 50 rounds: exactly one wins each time, no lost update");
}

void startup_selection()
{
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    static_cast<void>(s.open(dir, true));
    Selection sel;
    bool expl = true;
    check(s.startup(sel, &expl).ok && sel.text() == "neutral" && !expl, "no startup.json: neutral (implicit)");
    Preset a;
    static_cast<void>(s.create("Start", "", demo(), {}, 0, a));
    check(s.set_startup("custom:" + a.id).ok && s.startup(sel, &expl).ok && sel.text() == "custom:" + a.id && expl,
          "set_startup custom:<id>");
    check(!s.set_startup("custom:" + ciayn::presets::new_id()).ok && s.startup(sel).ok
              && sel.text() == "custom:" + a.id,
          "set_startup to a missing preset refused, selection unchanged");
    auto res = s.resolve("startup");
    check(res.error.empty() && res.custom && res.loaded == "custom:" + a.id
              && ciayn::control::same_config(res.config, demo()),
          "resolve(startup): the custom preset");
    check(s.resolve("demo").loaded == "demo" && s.resolve("neutral").loaded == "neutral",
          "resolve: factory presets");

    // A dangling reference written by hand: reported, resolved to neutral.
    const std::string ghost = ciayn::presets::new_id();
    {
        std::ofstream f(dir + "/startup.json");
        f << ciayn::presets::serialize_startup(*ciayn::presets::parse_selection("custom:" + ghost));
    }
    res = s.resolve("startup");
    check(!res.error.empty() && res.loaded == "neutral" && !res.custom, "dangling startup.json: neutral with an error");
    { std::ofstream f(dir + "/startup.json"); f << "garbage"; }
    res = s.resolve("startup");
    check(!res.error.empty() && res.loaded == "neutral", "corrupt startup.json: neutral with an error");
    res = s.resolve("custom:" + ghost);
    check(!res.error.empty() && res.loaded == "neutral", "missing custom preset: neutral with an error");
    PresetStore none;
    check(none.resolve("startup").loaded == "neutral" && !none.resolve("startup").error.empty(),
          "no preset directory: neutral with an error");
}

void deletion()
{
    PresetStore s;
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    static_cast<void>(s.open(dir, true));
    Preset a, b, c;
    static_cast<void>(s.create("A", "", demo(), {}, 0, a));
    static_cast<void>(s.create("B", "", demo(), {}, 0, b));
    static_cast<void>(s.create("C", "", demo(), {}, 0, c));
    Selection sel;

    // Not the startup preset ("active only" on the store side).
    static_cast<void>(s.set_startup("custom:" + b.id));
    auto r = s.remove(a.id, a.revision, "");
    check(r.ok && r.deleted && !r.startup_changed && s.startup(sel).ok && sel.text() == "custom:" + b.id
              && !exists(dir + "/" + a.id + ".json"),
          "delete a non-startup preset: file removed, startup unchanged");
    r = s.remove(b.id, b.revision + 7, "neutral");
    check(!r.ok && r.code == "conflict" && exists(dir + "/" + b.id + ".json"), "delete with a stale revision: conflict");

    // Startup preset: a replacement is required and validated.
    r = s.remove(b.id, b.revision, "");
    check(!r.ok && r.code == "invalid_value" && exists(dir + "/" + b.id + ".json") && s.startup(sel).ok
              && sel.text() == "custom:" + b.id,
          "delete the startup preset without a replacement: refused, nothing changed");
    r = s.remove(b.id, b.revision, "custom:" + b.id);
    check(!r.ok && exists(dir + "/" + b.id + ".json"), "replacement = the deleted preset: refused");
    r = s.remove(b.id, b.revision, "custom:" + ciayn::presets::new_id());
    check(!r.ok && exists(dir + "/" + b.id + ".json"), "replacement = a missing preset: refused");
    r = s.remove(b.id, b.revision, "custom:" + c.id);
    check(r.ok && r.deleted && r.startup_changed && r.startup == "custom:" + c.id && s.startup(sel).ok
              && sel.text() == "custom:" + c.id && !exists(dir + "/" + b.id + ".json") && startup_not_dangling(s),
          "delete the startup preset with a custom replacement: startup moved, file removed");
    r = s.remove(c.id, c.revision, "neutral");
    check(r.ok && r.deleted && r.startup == "neutral" && s.startup(sel).ok && sel.text() == "neutral",
          "delete the startup preset with replacement neutral");

    // Faults.
    Preset d;
    static_cast<void>(s.create("D", "", demo(), {}, 0, d));
    static_cast<void>(s.set_startup("custom:" + d.id));
    const std::string startup_before = slurp(dir + "/startup.json");

    s.faults.startup_write = {1, false};
    r = s.remove(d.id, 0, "demo");
    s.faults.startup_write = {};
    check(!r.ok && exists(dir + "/" + d.id + ".json") && slurp(dir + "/startup.json") == startup_before
              && startup_not_dangling(s),
          "(1) startup.json write fails: nothing changed");

    s.faults.fail_unlink = true;
    r = s.remove(d.id, 0, "demo");
    s.faults.fail_unlink = false;
    check(!r.ok && exists(dir + "/" + d.id + ".json") && s.startup(sel).ok && sel.text() == "custom:" + d.id
              && r.message.find("restored") != std::string::npos && startup_not_dangling(s),
          "(2) unlink fails: startup selection restored, preset still present");

    s.faults.fail_unlink = true;
    s.faults.startup_restore = {1, false};
    r = s.remove(d.id, 0, "demo");
    s.faults = {};
    check(!r.ok && exists(dir + "/" + d.id + ".json") && s.startup(sel).ok && sel.text() == "demo"
              && r.startup == "demo" && r.message.find("restoring") != std::string::npos && startup_not_dangling(s),
          "(3) unlink and restore fail: preset present, startup = the valid replacement, both reported");

    static_cast<void>(s.set_startup("custom:" + d.id));
    s.faults.crash_before_unlink = true;
    r = s.remove(d.id, 0, "neutral");
    s.faults = {};
    PresetStore reopened;
    static_cast<void>(reopened.open(dir, false));
    check(!r.ok && exists(dir + "/" + d.id + ".json") && reopened.startup(sel).ok && sel.text() == "neutral"
              && reopened.list().size() == 1 && startup_not_dangling(reopened),
          "(4) crash between the startup write and the unlink: preset present, startup = replacement");
}

void concurrent_delete_and_resolve()
{
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    PresetStore s;
    static_cast<void>(s.open(dir, true));
    // The "engine" resolves the startup selection continuously while
    // presets are created, made the startup preset and deleted 1000 times.
    std::atomic<bool> stop{false};
    std::atomic<int> errors{0}, got_custom{0}, got_replacement{0}, incomplete{0}, busy_rounds{0};
    std::thread engine([&] {
        PresetStore mine;
        static_cast<void>(mine.open(dir, false));
        while (!stop.load()) {
            ciayn::presets::Resolved res = mine.resolve("startup");
            // "busy" means the shared lock was not obtained within the wait
            // and nothing was read: the engine retries in rounds
            // (presets/startup.cpp). Writers here take the exclusive lock
            // back to back, so a polling reader can miss a whole round.
            // Retry the same way (bounded); a busy round is not "missing".
            for (int round = 0; res.busy && round < 20; ++round) {
                busy_rounds.fetch_add(1);
                res = mine.resolve("startup");
            }
            if (!res.error.empty())
                errors.fetch_add(1);
            else if (res.custom && ciayn::control::same_config(res.config, demo()))
                got_custom.fetch_add(1);
            else if (res.custom)
                incomplete.fetch_add(1);
            else
                got_replacement.fetch_add(1);
            // The real engine resolves once per start; a pause keeps this
            // loop from starving the writers' exclusive lock.
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    });
    int failed_ops = 0;
    for (int i = 0; i < 1000; ++i) {
        Preset p;
        failed_ops += !s.create("P" + std::to_string(i), "", demo(), {}, 0, p).ok;
        failed_ops += !s.set_startup("custom:" + p.id).ok;
        std::this_thread::sleep_for(std::chrono::microseconds(200));   // let the engine see it
        failed_ops += !s.remove(p.id, 0, "neutral").ok;
    }
    stop.store(true);
    engine.join();
    std::string name = "concurrent delete and startup resolution (1000 cycles): complete preset ("
        + std::to_string(got_custom.load()) + "x) or replacement (" + std::to_string(got_replacement.load())
        + "x), never missing (" + std::to_string(errors.load()) + "), failed operations "
        + std::to_string(failed_ops) + "; busy lock rounds retried " + std::to_string(busy_rounds.load());
    check(failed_ops == 0 && errors.load() == 0 && incomplete.load() == 0 && got_custom.load() > 0
              && got_replacement.load() > 0,
          name.c_str());
}

// M18 §4.3: a reader never reads while a writer holds the library. A
// writer holds the exclusive lock for 2 s with the library in a
// mid-change state (startup = neutral, the old preset gone, the new one not
// yet written); readers waiting 500 ms report busy without opening a
// single file, and a reader waiting longer gets the finished state.
void readers_wait_for_writers()
{
    const std::string dir = fresh_dir();
    std::filesystem::create_directories(std::filesystem::path(dir).parent_path());
    PresetStore s;
    static_cast<void>(s.open(dir, true));
    Preset old_p;
    static_cast<void>(s.create("Old", "", demo(), {}, 0, old_p));
    static_cast<void>(s.set_startup("custom:" + old_p.id));
    const std::string new_id = ciayn::presets::new_id();

    std::atomic<int> phase{0};   // 1 = mid-change state reached, 2 = committed
    std::thread writer([&] {
        ciayn::control::DirLock lock;
        std::string error;
        if (!lock.lock(s.dir_fd(), ".lock", ciayn::control::DirLock::Kind::exclusive,
                       std::chrono::milliseconds(2000), error))
            return;
        // Mid-change: startup moved to neutral, old preset removed.
        static_cast<void>(ciayn::control::write_atomic(s.dir_fd(), "startup.json",
                                                       ciayn::presets::serialize_startup({"factory", "neutral"}),
                                                       ciayn::control::WriteMode::replace, error));
        static_cast<void>(::unlinkat(s.dir_fd(), (old_p.id + ".json").c_str(), 0));
        phase.store(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
        // Commit: the new preset, then startup names it.
        Preset np = old_p;
        np.id = new_id;
        np.name = "New";
        np.config.limiter.ceiling_db = -7.0;
        static_cast<void>(ciayn::control::write_atomic(s.dir_fd(), new_id + ".json", ciayn::presets::serialize(np),
                                                       ciayn::control::WriteMode::create_new, error));
        static_cast<void>(ciayn::control::write_atomic(s.dir_fd(), "startup.json",
                                                       ciayn::presets::serialize_startup({"custom", new_id}),
                                                       ciayn::control::WriteMode::replace, error));
        phase.store(2);
    });
    while (phase.load() == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    PresetStore reader;
    static_cast<void>(reader.open(dir, false));
    reader.set_reader_wait(std::chrono::milliseconds(300));
    const auto t0 = std::chrono::steady_clock::now();
    const ciayn::presets::Resolved busy = reader.resolve("startup", std::chrono::milliseconds(500));
    const auto waited = std::chrono::steady_clock::now() - t0;
    check(busy.busy && !busy.custom && busy.loaded == "neutral" && reader.file_reads() == 0
              && waited >= std::chrono::milliseconds(450) && phase.load() == 1,
          "(a) lock held > 500 ms: resolve reports busy and reads no file");
    std::vector<Entry> entries;
    Selection sel;
    Preset x;
    const auto lr = reader.list(entries);
    const auto sr = reader.startup(sel);
    const auto rr = reader.read(old_p.id, x);
    check(lr.code == "busy" && sr.code == "busy" && rr.code == "busy" && entries.empty() && reader.file_reads() == 0,
          "(a) list, startup and read report busy and read nothing");

    // (b) A reader that waits longer than the hold sees only the finished state.
    const ciayn::presets::Resolved done = reader.resolve("startup", std::chrono::milliseconds(3000));
    check(phase.load() == 2 && !done.busy && done.custom && done.preset.id == new_id
              && done.config.limiter.ceiling_db == -7.0,
          "(b) a reader waiting out the writer gets the complete new startup preset, never the mid state");
    writer.join();

    // Engine start-up: busy rounds, then neutral with a busy error.
    {
        ciayn::control::DirLock held;
        std::string error;
        static_cast<void>(held.lock(s.dir_fd(), ".lock", ciayn::control::DirLock::Kind::exclusive,
                                    std::chrono::milliseconds(2000), error));
        const auto st = ciayn::presets::load_startup("startup", dir, std::chrono::milliseconds(700),
                                                     std::chrono::milliseconds(200));
        check(st.report.loaded == "neutral" && st.report.error.find("busy") != std::string::npos,
              "start-up while the library stays busy: neutral with a 'busy' error");
    }
    {
        auto* held = new ciayn::control::DirLock;
        std::string error;
        static_cast<void>(held->lock(s.dir_fd(), ".lock", ciayn::control::DirLock::Kind::exclusive,
                                     std::chrono::milliseconds(2000), error));
        std::thread release([held] {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            delete held;
        });
        const auto st = ciayn::presets::load_startup("startup", dir);
        release.join();
        check(st.report.error.empty() && st.report.loaded == "custom:" + new_id,
              "start-up while the library is busy for 1.5 s: waits, then loads the startup preset");
    }
}

} // namespace

int main()
{
    char tmpl[] = "/tmp/ciayn-presets-test-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr)
        return 2;
    base = tmpl;
    open_and_basics();
    atomic_write_faults();
    hostile_files();
    read_only_directory();
    concurrent_writers();
    startup_selection();
    deletion();
    concurrent_delete_and_resolve();
    readers_wait_for_writers();
    std::error_code ec;
    std::filesystem::permissions(base, std::filesystem::perms::owner_all, ec);
    std::filesystem::remove_all(base, ec);
    return ciayn::test::finish("preset store");
}
