// SPDX-License-Identifier: GPL-3.0-or-later
// Library backup (M18 §3) and restore planning (§4.1): contents, unsafe
// files, verification against every kind of damage, read-only preview,
// per-entry actions, omissions and the "exact" claim.

#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/backup.hpp>
#include <ciayn/presets/digest.hpp>

#include "test_check.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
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
}

// name -> (bytes, mtime) of every file in a directory.
std::map<std::string, std::pair<std::string, long long>> state(const std::string& dir)
{
    std::map<std::string, std::pair<std::string, long long>> m;
    for (const auto& e : fs::directory_iterator(dir)) {
        struct stat st {};
        ::lstat(e.path().c_str(), &st);
        m[e.path().filename().string()] = {fs::is_regular_file(e.symlink_status()) ? slurp(e.path()) : "",
                                           static_cast<long long>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec};
    }
    return m;
}

ciayn::control::ChainConfig cfg(double ceiling)
{
    auto c = *factory_config("demo");
    c.limiter.ceiling_db = ceiling;
    return c;
}

struct Lib {
    std::string dir;
    PresetStore store;
    Preset a, b;
    std::string invalid_id, incompatible_id, symlink_id;
};

// Two presets, an invalid and an incompatible file, a symlinked preset
// file, a hard-linked one, and junk that is never part of a backup.
void make_mixed(Lib& l, bool unsafe = true)
{
    l.dir = fresh_dir();
    static_cast<void>(l.store.open(l.dir, false));
    static_cast<void>(l.store.create("Alpha", "", cfg(-3), {}, 48000, l.a));
    static_cast<void>(l.store.create("Beta", "", cfg(-6), {}, 48000, l.b));
    static_cast<void>(l.store.set_startup("custom:" + l.b.id));
    l.invalid_id = new_id();
    spit(l.dir + "/" + l.invalid_id + ".json", "{\"format\": \"ciayn-preset\", broken");
    l.incompatible_id = new_id();
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(slurp(l.dir + "/" + l.a.id + ".json"), doc, e));
    doc.set("id", l.incompatible_id);
    doc.set("name", "From the future");
    doc.set("schema_version", 7);
    spit(l.dir + "/" + l.incompatible_id + ".json", doc.dump());
    if (unsafe) {
        l.symlink_id = new_id();
        static_cast<void>(::symlink((l.dir + "/" + l.a.id + ".json").c_str(),
                                    (l.dir + "/" + l.symlink_id + ".json").c_str()));
    }
    spit(l.dir + "/.tmp-junk", "x");
    spit(l.dir + "/notes.txt", "x");
}

void contents()
{
    Lib l;
    make_mixed(l);
    std::string text;
    Backup info;
    check(make_backup(l.store, text, &info).ok, "backup of a mixed library");
    check(info.entries.size() == 4 && info.excluded.size() == 1 && info.excluded[0].id == l.symlink_id
              && info.excluded[0].reason.find("symbolic link") != std::string::npos,
          "4 entries (ok, ok, invalid, incompatible); the symlink excluded with its reason");
    bool exact = true;
    std::map<std::string, Status> st;
    for (const auto& e : info.entries) {
        exact = exact && e.content == slurp(l.dir + "/" + e.id + ".json");
        st[e.id] = e.status;
    }
    check(exact, "every entry byte-exact");
    check(st[l.invalid_id] == Status::invalid && st[l.incompatible_id] == Status::incompatible
              && st[l.a.id] == Status::ok,
          "statuses recorded");
    check(info.startup == "custom:" + l.b.id && info.startup_explicit, "startup selection recorded");
    check(text.find(".tmp-junk") == std::string::npos && text.find("notes.txt") == std::string::npos
              && text.find(".lock") == std::string::npos && text.find(l.dir) == std::string::npos,
          "no lock, temporary or foreign files, no paths");
    const VerifyResult v = verify_backup(text);
    check(v.ok && v.backup.entries.size() == 4 && v.backup.excluded.size() == 1, "the backup verifies");

    // Empty library.
    PresetStore empty;
    static_cast<void>(empty.open(fresh_dir(), false));
    std::string et;
    check(make_backup(empty, et).ok && verify_backup(et).ok && verify_backup(et).backup.entries.empty()
              && verify_backup(et).backup.startup == "neutral",
          "empty library: valid backup, neutral startup");

    // Progress is reported and cancellation is honoured.
    std::size_t calls = 0;
    check(make_backup(l.store, text, nullptr, [&](Stage, std::size_t, std::size_t) { ++calls; return true; }).ok
              && calls >= 4,
          "backup reports progress");
    check(make_backup(l.store, text, nullptr, [](Stage, std::size_t, std::size_t) { return false; }).code
              == "cancelled",
          "backup can be cancelled");
}

std::string tamper(const std::string& text, const std::function<void(json::Value&)>& f)
{
    json::Value doc;
    json::ParseError e;
    json::Limits lim;
    lim.max_members = 2000;
    lim.max_string_bytes = 100000;
    lim.max_total_values = 100000;
    static_cast<void>(json::parse(text, doc, e, lim));
    f(doc);
    return doc.dump();
}

json::Value& entry(json::Value& doc, std::size_t i)
{
    return const_cast<json::Value&>(doc.find("entries")->items()[i]);
}

void verification()
{
    Lib l;
    make_mixed(l, false);
    std::string text;
    static_cast<void>(make_backup(l.store, text));
    check(verify_backup(text).ok, "baseline verifies");
    const auto refused = [&](const std::string& t, const char* what) {
        const VerifyResult v = verify_backup(t);
        check(!v.ok && !v.error.empty(), (std::string(what) + " -> refused: " + v.error).c_str());
    };
    // A flipped bit in the content of every entry.
    for (std::size_t i = 0; i < 4; ++i) {
        refused(tamper(text, [&](json::Value& d) {
                    json::Value& e = entry(d, i);
                    auto bytes = *base64_decode(e.find("content")->as_string());
                    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x04);
                    e.set("content", base64_encode(bytes));
                }),
                ("flipped bit in entry " + std::to_string(i)).c_str());
    }
    refused(tamper(text, [&](json::Value& d) { entry(d, 0).set("bytes", entry(d, 0).find("bytes")->as_number() + 1); }),
            "changed size");
    refused(tamper(text, [&](json::Value& d) { entry(d, 0).set("sha256", std::string(64, 'a')); }), "changed sha256");
    refused(tamper(text, [&](json::Value& d) {
                // Content and checksum changed consistently: only the manifest catches it.
                json::Value& e = entry(d, 0);
                auto bytes = *base64_decode(e.find("content")->as_string());
                bytes += " ";
                e.set("content", base64_encode(bytes));
                e.set("bytes", static_cast<std::uint64_t>(bytes.size()));
                e.set("sha256", sha256_hex(bytes));
            }),
            "content and checksum replaced together (manifest)");
    for (std::size_t i = 0; i < 4; ++i)
        refused(tamper(text, [&](json::Value& d) {
                    const bool was_invalid = entry(d, i).find("status")->as_string() == "invalid";
                    entry(d, i).set("status", was_invalid ? "ok" : "invalid");
                }),
                ("changed status of entry " + std::to_string(i)).c_str());
    refused(tamper(text, [&](json::Value& d) {
                json::Value s = json::Value::object();
                s.set("selection", "custom:" + l.a.id);
                s.set("explicit", true);
                d.set("startup", s);
            }),
            "changed startup");
    refused(tamper(text, [&](json::Value& d) {
                json::Value arr = json::Value::array();
                for (std::size_t i = 1; i < d.find("entries")->items().size(); ++i)
                    arr.push(d.find("entries")->items()[i]);
                d.set("entries", arr);
            }),
            "removed entry");
    refused(tamper(text, [&](json::Value& d) {
                json::Value arr = *d.find("entries");
                json::Value e = arr.items()[0];
                e.set("id", std::string(32, 'f'));
                e.set("file", std::string(32, 'f') + ".json");
                arr.push(e);
                d.set("entries", arr);
            }),
            "added entry");
    refused(tamper(text, [&](json::Value& d) { d.set("manifest_sha256", std::string(64, '0')); }), "manifest mismatch");
    refused(tamper(text, [&](json::Value& d) {
                json::Value arr = *d.find("entries");
                arr.push(arr.items()[0]);
                d.set("entries", arr);
            }),
            "duplicate id");
    for (const char* bad : {"../x.json", "/etc/passwd", "a/b.json", "startup.json", "ABCDEF.json"})
        refused(tamper(text, [&](json::Value& d) { entry(d, 0).set("file", bad); }),
                (std::string("unsafe file name ") + bad).c_str());
    refused(tamper(text, [&](json::Value& d) { entry(d, 0).set("content", "@@@@"); }), "bad base64");
    refused(tamper(text, [&](json::Value& d) { entry(d, 0).set("bytes", 70000); }), "oversize entry");
    refused(tamper(text, [&](json::Value& d) { d.set("format_version", 2); }), "format_version 2");
    refused(tamper(text, [&](json::Value& d) { d.set("format", "zip"); }), "wrong format");
    // Duplicate name: a second entry with Alpha's name under another id.
    {
        json::Value doc;
        json::ParseError e;
        static_cast<void>(json::parse(slurp(l.dir + "/" + l.a.id + ".json"), doc, e));
        const std::string nid = std::string(31, '0') + "1";
        doc.set("id", nid);
        const std::string bytes = doc.dump();
        refused(tamper(text, [&](json::Value& d) {
                    json::Value arr = json::Value::array();
                    json::Value ne = entry(d, 0);
                    ne.set("id", nid);
                    ne.set("file", nid + ".json");
                    ne.set("name", "Alpha");
                    ne.set("status", "ok");
                    ne.set("bytes", static_cast<std::uint64_t>(bytes.size()));
                    ne.set("sha256", sha256_hex(bytes));
                    ne.set("content", base64_encode(bytes));
                    arr.push(ne);
                    for (const auto& x : d.find("entries")->items())
                        arr.push(x);
                    d.set("entries", arr);
                }),
                "duplicate preset name");
    }
    // Truncation at every KiB.
    int ok = 0, total = 0;
    for (std::size_t cut = 0; cut < text.size(); cut += 1024) {
        ++total;
        ok += !verify_backup(text.substr(0, cut)).ok;
    }
    check(ok == total, ("truncated at every 1 KiB: refused (" + std::to_string(total) + " cuts)").c_str());
    // Archive and entry-count limits.
    check(!verify_backup(std::string(max_backup_bytes + 1, ' ')).ok, "archive larger than 96 MiB refused");
    {
        std::string many = "{\"format\": \"ciayn-preset-backup\", \"format_version\": 1, \"entries\": [";
        for (int i = 0; i < 1001; ++i)
            many += i ? ",{}" : "{}";
        many += "], \"excluded\": []}";
        check(!verify_backup(many).ok, "more than 1000 entries refused");
    }
    // Startup naming an invalid entry: a warning, not a refusal.
    {
        Backup b = verify_backup(text).backup;
        b.startup = "custom:" + l.invalid_id;
        const VerifyResult v = verify_backup(serialize_backup(b));
        check(v.ok && !v.warnings.empty(), "startup reference to an invalid entry: warning");
    }
}

void restore_planning()
{
    Lib l;
    make_mixed(l);
    std::string text;
    static_cast<void>(make_backup(l.store, text));
    const Backup backup = verify_backup(text).backup;

    // Read-only preview: bytes and mtimes unchanged.
    const auto before = state(l.dir);
    RestorePlan plan;
    check(plan_restore(l.store, backup, {}, plan).ok && state(l.dir) == before, "preview leaves the library unchanged");
    check(plan.count("already_present") == 4 && plan.omitted().size() == 1
              && plan.omitted()[0]->reason == "excluded_at_backup" && !plan.exact && !plan.not_managed.empty(),
          "same library, merge: all present, the excluded file listed as omitted, not exact");

    // Into an empty directory, replace: the invalid / incompatible files are
    // restored read-only; the symlink stays omitted.
    PresetStore empty;
    static_cast<void>(empty.open(fresh_dir(), false));
    RestoreOptions rep;
    rep.mode = RestoreMode::replace;
    check(plan_restore(empty, backup, rep, plan).ok && plan.count("add") == 2 && plan.count("add_readonly") == 2
              && plan.omitted().size() == 1 && !plan.exact && plan.startup_after == "custom:" + l.b.id,
          "replace into empty: 2 add, 2 read-only, 1 omitted (excluded), not exact");

    // A backup without unsafe files restores exactly.
    Lib clean;
    make_mixed(clean, false);
    std::string ct;
    static_cast<void>(make_backup(clean.store, ct));
    const Backup cb = verify_backup(ct).backup;
    check(plan_restore(empty, cb, rep, plan).ok && plan.exact && plan.count("add_readonly") == 2,
          "replace of a backup with invalid / incompatible files: exact");
    // Merge is never exact.
    check(plan_restore(empty, cb, {}, plan).ok && !plan.exact, "merge: never claims exact");

    // Conflicts.
    PresetStore other;
    const std::string od = fresh_dir();
    static_cast<void>(other.open(od, false));
    // Same id, different content (Alpha), and an invalid entry's id taken locally.
    {
        Preset p;
        static_cast<void>(other.create("Gamma", "", cfg(-9), {}, 0, p));
        json::Value doc;
        json::ParseError e;
        static_cast<void>(json::parse(slurp(clean.dir + "/" + clean.a.id + ".json"), doc, e));
        doc.set("description", "changed locally");
        spit(od + "/" + clean.a.id + ".json", doc.dump());
        spit(od + "/" + clean.invalid_id + ".json", "local garbage");
    }
    RestoreOptions keep;
    check(plan_restore(other, cb, keep, plan).ok, "plan merge keep-local");
    std::map<std::string, const RestoreItem*> by;
    for (const auto& i : plan.items)
        by[i.id] = &i;
    check(by[clean.a.id]->action == "omitted" && by[clean.a.id]->reason == "conflict_kept_local"
              && by[clean.invalid_id]->action == "omitted",
          "keep-local: conflicts omitted and listed");
    RestoreOptions both;
    both.on_conflict = ConflictPolicy::keep_both;
    static_cast<void>(plan_restore(other, cb, both, plan));
    by.clear();
    for (const auto& i : plan.items)
        by[i.id] = &i;
    check(by[clean.a.id]->action == "keep_both" && by[clean.a.id]->final_id != clean.a.id
              && by[clean.a.id]->final_name == "Alpha (restored)",
          "keep-both: a new id, name 'X (restored)'");
    check(by[clean.invalid_id]->action == "omitted" && by[clean.invalid_id]->reason == "conflict_unrewritable",
          "keep-both on an invalid entry: omitted as conflict_unrewritable (never rewritten)");
    RestoreOptions use;
    use.on_conflict = ConflictPolicy::use_backup;
    static_cast<void>(plan_restore(other, cb, use, plan));
    by.clear();
    for (const auto& i : plan.items)
        by[i.id] = &i;
    check(by[clean.a.id]->action == "replace" && by[clean.invalid_id]->action == "replace" && plan.needs_snapshot,
          "use-backup: replaced (snapshot needed)");
    // Startup: keep (default) vs backup.
    check(plan.startup_after == "neutral", "merge keeps the local startup");
    RestoreOptions sb;
    sb.startup = StartupPolicy::backup;
    static_cast<void>(plan_restore(other, cb, sb, plan));
    check(plan.startup_after == "custom:" + clean.b.id, "startup from the backup");
    // Replace removes local-only presets.
    static_cast<void>(plan_restore(other, cb, rep, plan));
    check(plan.count("remove") == 1 && plan.count("replace") == 2 && plan.needs_snapshot && plan.exact,
          "replace: local-only preset removed, conflicts replaced, exact");
    // Name clash with another id under merge.
    {
        const std::string nd = fresh_dir();
        PresetStore ns;
        static_cast<void>(ns.open(nd, false));
        Preset p;
        static_cast<void>(ns.create("alpha", "", cfg(-12), {}, 0, p));
        static_cast<void>(plan_restore(ns, cb, both, plan));
        bool renamed = false;
        for (const auto& i : plan.items)
            renamed = renamed || (i.id == clean.a.id && i.action == "add" && i.final_name == "Alpha (restored)");
        check(renamed, "name clash with another id: renamed '(restored)'");
        static_cast<void>(plan_restore(ns, cb, keep, plan));
        bool skipped = false;
        for (const auto& i : plan.items)
            skipped = skipped || (i.id == clean.a.id && i.reason == "skipped_by_policy");
        check(skipped, "name clash under keep-local: skipped and listed");
    }
}

// A backup made by CiAYN 1.0 (preset schema 1) recorded "ok" for its own
// files; this version reads those bytes as "upgraded". The archive still
// verifies. The same mismatch for a current-schema file is still refused.
void older_schema_backup()
{
    Lib l;
    make_mixed(l, false);
    std::string text;
    static_cast<void>(make_backup(l.store, text));
    const VerifyResult base_v = verify_backup(text);
    std::size_t i = 0;
    while (i < base_v.backup.entries.size() && base_v.backup.entries[i].id != l.a.id)
        ++i;
    check(i < base_v.backup.entries.size(), "older schema: entry for Alpha found");
    if (i >= base_v.backup.entries.size())
        return;

    // Turn Alpha into a schema-1 file: no v1.1 switches, schema_version 1.
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(base_v.backup.entries[i].content, doc, e));
    json::Value params = json::Value::object();
    for (const auto& [k, v] : doc.find("parameters")->members())
        if (k.find(".enabled") == std::string::npos)
            params.set(k, v);
    doc.set("parameters", params);
    doc.set("schema_version", 1);
    const std::string old_bytes = doc.dump() + "\n";

    const auto with_entry = [&](const std::string& bytes, const char* status) {
        Backup b = base_v.backup;
        b.entries[i].content = bytes;
        b.entries[i].sha256 = sha256_hex(bytes);
        b.entries[i].status = std::string(status) == "ok" ? Status::ok : Status::upgraded;
        const std::string manifest = manifest_digest(b);
        return tamper(text, [&](json::Value& d) {
            json::Value& en = entry(d, i);
            en.set("content", base64_encode(bytes));
            en.set("bytes", static_cast<std::uint64_t>(bytes.size()));
            en.set("sha256", sha256_hex(bytes));
            en.set("status", status);
            d.set("manifest_sha256", manifest);
        });
    };

    const VerifyResult v = verify_backup(with_entry(old_bytes, "ok"));
    check(v.ok, ("schema-1 file recorded ok (a 1.0 backup) verifies: " + v.error).c_str());
    check(v.ok && v.backup.entries[i].status == Status::ok, "the recorded status is kept (manifest-covered)");

    // Current schema recorded as "upgraded": still a mismatch, still refused.
    const VerifyResult w = verify_backup(with_entry(base_v.backup.entries[i].content, "upgraded"));
    check(!w.ok, ("current-schema file recorded upgraded -> refused: " + w.error).c_str());
    // A schema-1 file recorded "invalid": refused.
    const std::string bad = tamper(with_entry(old_bytes, "ok"), [&](json::Value& d) { entry(d, i).set("status", "invalid"); });
    check(!verify_backup(bad).ok, "schema-1 file recorded invalid -> refused");
}

} // namespace

int main()
{
    char tmpl[] = "/tmp/ciayn-backup-test-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr)
        return 2;
    base = tmpl;
    contents();
    verification();
    older_schema_backup();
    restore_planning();
    std::error_code ec;
    fs::remove_all(base, ec);
    return ciayn::test::finish("preset backup");
}
