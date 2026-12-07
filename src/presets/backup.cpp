// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/backup.hpp>

#include <ciayn/presets/digest.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <thread>

namespace ciayn::presets {

namespace json = control::json;

namespace {

OpResult fail(std::string code, std::string message)
{
    OpResult r;
    r.ok = false;
    r.code = std::move(code);
    r.message = std::move(message);
    return r;
}

bool cancelled(const Progress& p, Stage s, std::size_t done, std::size_t total)
{
    return p && !p(s, done, total);
}

std::optional<Status> status_from(std::string_view s)
{
    if (s == "ok")
        return Status::ok;
    if (s == "upgraded")
        return Status::upgraded;
    if (s == "invalid")
        return Status::invalid;
    if (s == "incompatible")
        return Status::incompatible;
    return std::nullopt;
}

bool loadable(Status s)
{
    return s == Status::ok || s == Status::upgraded;
}

std::string startup_of(const LibraryScan& scan, bool* is_explicit)
{
    if (is_explicit != nullptr)
        *is_explicit = false;
    if (scan.startup_result != control::ReadResult::ok)
        return "neutral";
    Selection sel;
    if (!parse_startup(scan.startup_bytes, sel).empty())
        return "neutral";
    if (is_explicit != nullptr)
        *is_explicit = true;
    return sel.text();
}

// The reason part of read_regular's "<file>: reason".
std::string reason_of(const RawFile& f)
{
    const std::size_t colon = f.error.find(": ");
    std::string r = colon == std::string::npos ? std::string(to_string(f.result)) : f.error.substr(colon + 2);
    for (char& c : r)
        if (static_cast<unsigned char>(c) < 0x20)
            c = ' ';
    return r;
}

bool one_line(const std::string& s)
{
    return json::valid_utf8(s)
           && std::none_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

} // namespace

std::string manifest_digest(const Backup& b)
{
    std::string m = std::string(backup_format_name) + " " + std::to_string(backup_format_version) + "\n";
    for (const BackupEntry& e : b.entries)
        m += e.id + ".json " + std::to_string(e.content.size()) + " " + e.sha256 + " " + to_string(e.status) + "\n";
    m += "startup " + b.startup + (b.startup_explicit ? " explicit" : " default") + "\n";
    for (const BackupExcluded& x : b.excluded)
        m += "excluded " + x.id + ".json " + x.reason + "\n";
    return sha256_hex(m);
}

Backup backup_of(const LibraryScan& scan, const Progress& progress)
{
    Backup b;
    b.created_at = now_utc();
    b.created_by = CIAYN_ENGINE_VERSION;
    b.startup = startup_of(scan, &b.startup_explicit);
    std::size_t done = 0;
    for (const RawFile& f : scan.files) {
        if (progress)
            static_cast<void>(progress(Stage::hashing, done, scan.files.size()));
        ++done;
        if (f.result != control::ReadResult::ok) {
            b.excluded.push_back({f.id, reason_of(f)});
            continue;
        }
        BackupEntry e;
        e.id = f.id;
        Preset p;
        const ParseResult r = parse_preset(f.bytes, f.id, p);
        e.status = r.status;
        if (loadable(r.status)) {
            e.name = p.name;
            e.revision = p.revision;
            if (const json::Value* v = p.raw.find("schema_version"); v != nullptr && v->is_number())
                e.schema = static_cast<int>(v->as_number());
        }
        e.sha256 = sha256_hex(f.bytes);
        e.content = f.bytes;
        b.entries.push_back(std::move(e));
    }
    if (progress)
        static_cast<void>(progress(Stage::hashing, done, scan.files.size()));
    return b;
}

std::string serialize_backup(const Backup& b)
{
    std::string out = "{\"format\": ";
    json::write_string(out, backup_format_name);
    out += ", \"format_version\": " + std::to_string(backup_format_version);
    out += ",\n \"created_at\": ";
    json::write_string(out, b.created_at);
    out += ", \"created_by\": {\"app\": \"ciayn-audio\", \"version\": ";
    json::write_string(out, b.created_by);
    out += "},\n \"preset_schema_version\": " + std::to_string(schema_version);
    out += ",\n \"startup\": {\"selection\": ";
    json::write_string(out, b.startup);
    out += std::string(", \"explicit\": ") + (b.startup_explicit ? "true" : "false") + "},\n \"entries\": [";
    for (std::size_t i = 0; i < b.entries.size(); ++i) {
        const BackupEntry& e = b.entries[i];
        out += i == 0 ? "\n  " : ",\n  ";
        json::Value v = json::Value::object();
        v.set("file", e.id + ".json");
        v.set("id", e.id);
        v.set("name", e.name.empty() ? json::Value(nullptr) : json::Value(e.name));
        v.set("status", to_string(e.status));
        v.set("schema_version", e.schema == 0 ? json::Value(nullptr) : json::Value(e.schema));
        v.set("revision", e.revision == 0 ? json::Value(nullptr) : json::Value(e.revision));
        v.set("bytes", static_cast<std::uint64_t>(e.content.size()));
        v.set("sha256", e.sha256);
        v.set("content", base64_encode(e.content));
        v.dump_to(out);
    }
    out += "],\n \"excluded\": [";
    for (std::size_t i = 0; i < b.excluded.size(); ++i) {
        out += i == 0 ? "\n  " : ",\n  ";
        json::Value v = json::Value::object();
        v.set("file", b.excluded[i].id + ".json");
        v.set("reason", b.excluded[i].reason);
        v.dump_to(out);
    }
    out += "],\n \"manifest_sha256\": ";
    json::write_string(out, manifest_digest(b));
    out += "}\n";
    return out;
}

OpResult make_backup(const PresetStore& store, std::string& text, Backup* info, const Progress& progress)
{
    if (progress && !progress(Stage::reading, 0, 1))
        return fail("cancelled", "cancelled");
    LibraryScan scan;
    if (OpResult r = store.scan(scan); !r.ok)
        return r;
    std::size_t safe = 0;
    for (const RawFile& f : scan.files)
        safe += f.result == control::ReadResult::ok;
    if (safe > max_backup_entries || scan.files.size() - safe > max_backup_entries)
        return fail("invalid_value", "the library has more than " + std::to_string(max_backup_entries)
                                         + " preset files; a backup holds at most that many");
    // Test hook: a slow disk (one delay per entry; never set in production).
    const int delay = store.faults.fsync_delay_ms;
    const Progress slowed = delay <= 0 ? progress : Progress([&](Stage st, std::size_t d, std::size_t t) {
        if (d < t)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return !progress || progress(st, d, t);
    });
    Backup b = backup_of(scan, slowed);
    if (progress && !progress(Stage::hashing, scan.files.size(), scan.files.size()))
        return fail("cancelled", "cancelled");
    text = serialize_backup(b);
    if (text.size() > max_backup_bytes)
        return fail("invalid_value", "the backup would exceed " + std::to_string(max_backup_bytes) + " bytes");
    if (info != nullptr)
        *info = std::move(b);
    return {};
}

VerifyResult verify_backup(std::string_view text, const Progress& progress)
{
    VerifyResult res;
    const auto bad = [&res](std::string why) {
        res.ok = false;
        res.error = std::move(why);
        res.backup = Backup {};
        return res;
    };
    if (text.size() > max_backup_bytes)
        return bad("larger than " + std::to_string(max_backup_bytes) + " bytes");
    if (cancelled(progress, Stage::verifying, 0, 1)) {
        res.cancelled = true;
        return bad("cancelled");
    }
    json::Limits limits;
    limits.max_depth = 8;
    limits.max_members = max_backup_entries;
    limits.max_string_bytes = 90 * 1024;
    limits.max_total_values = 20000;
    json::Value doc;
    json::ParseError perr;
    if (!json::parse(text, doc, perr, limits))
        return bad("not a valid backup (" + perr.message + " at byte " + std::to_string(perr.offset)
                   + "): corrupted or truncated");
    if (!doc.is_object())
        return bad("not a backup (not a JSON object)");
    const json::Value* fmt = doc.find("format");
    if (fmt == nullptr || !fmt->is_string() || fmt->as_string() != backup_format_name)
        return bad("not a CiAYN preset backup");
    const json::Value* ver = doc.find("format_version");
    if (ver == nullptr || !ver->is_number() || ver->as_number() < 1 || ver->as_number() != static_cast<int>(ver->as_number()))
        return bad("format_version must be a positive integer");
    if (ver->as_number() > backup_format_version)
        return bad("made by a newer CiAYN (backup format " + std::to_string(static_cast<int>(ver->as_number()))
                   + "; this version reads " + std::to_string(backup_format_version) + ")");
    Backup& b = res.backup;
    if (const json::Value* v = doc.find("created_at"); v != nullptr && v->is_string())
        b.created_at = v->as_string();
    if (const json::Value* by = doc.find("created_by"); by != nullptr && by->is_object())
        if (const json::Value* v = by->find("version"); v != nullptr && v->is_string())
            b.created_by = v->as_string();
    const json::Value* st = doc.find("startup");
    const json::Value* sel = st != nullptr && st->is_object() ? st->find("selection") : nullptr;
    const json::Value* sx = st != nullptr && st->is_object() ? st->find("explicit") : nullptr;
    if (sel == nullptr || !sel->is_string() || !parse_selection(sel->as_string()) || sx == nullptr || !sx->is_bool())
        return bad("startup must be {\"selection\": neutral|demo|custom:<id>, \"explicit\": bool}");
    b.startup = sel->as_string();
    b.startup_explicit = sx->as_bool();

    const json::Value* entries = doc.find("entries");
    const json::Value* excluded = doc.find("excluded");
    if (entries == nullptr || !entries->is_array() || excluded == nullptr || !excluded->is_array())
        return bad("entries and excluded must be arrays");
    std::set<std::string> ids;
    std::vector<std::string> names;
    std::size_t done = 0;
    for (const json::Value& e : entries->items()) {
        if (cancelled(progress, Stage::verifying, done, entries->items().size())) {
            res.cancelled = true;
            return bad("cancelled");
        }
        const std::string where = "entry " + std::to_string(++done);
        if (!e.is_object())
            return bad(where + ": not an object");
        const json::Value* file = e.find("file");
        const json::Value* id = e.find("id");
        if (file == nullptr || id == nullptr || !file->is_string() || !id->is_string() || !valid_id(id->as_string())
            || file->as_string() != id->as_string() + ".json")
            return bad(where + ": unsafe or invalid file name (must be <32 hex>.json matching the id)");
        BackupEntry be;
        be.id = id->as_string();
        if (!ids.insert(be.id).second)
            return bad(where + ": duplicate entry " + be.id);
        const json::Value* status = e.find("status");
        const auto s = status != nullptr && status->is_string() ? status_from(status->as_string()) : std::nullopt;
        if (!s)
            return bad(where + ": unknown status");
        be.status = *s;
        const json::Value* bytes = e.find("bytes");
        const json::Value* sha = e.find("sha256");
        const json::Value* content = e.find("content");
        if (bytes == nullptr || !bytes->is_number() || sha == nullptr || !sha->is_string()
            || !valid_sha256_hex(sha->as_string()) || content == nullptr || !content->is_string())
            return bad(where + " (" + be.id + "): bytes, sha256 and content are required");
        const double n = bytes->as_number();
        if (n < 0 || n > static_cast<double>(max_file_bytes) || n != static_cast<double>(static_cast<std::uint64_t>(n)))
            return bad(where + " (" + be.id + "): size out of range");
        auto decoded = base64_decode(content->as_string());
        if (!decoded)
            return bad(where + " (" + be.id + "): content is not valid base64");
        if (decoded->size() != static_cast<std::size_t>(n))
            return bad(where + " (" + be.id + "): size does not match (corrupted)");
        be.sha256 = sha->as_string();
        if (sha256_hex(*decoded) != be.sha256)
            return bad(where + " (" + be.id + "): checksum mismatch (corrupted)");
        be.content = std::move(*decoded);
        Preset p;
        const ParseResult r = parse_preset(be.content, be.id, p);
        // A backup made by an older CiAYN recorded "ok" for a file of its own
        // (older) preset schema; this version reads the same bytes as
        // "upgraded". That is the only accepted difference; the recorded
        // status is kept (it is covered by the manifest checksum).
        const json::Value* cs = p.raw.is_object() ? p.raw.find("schema_version") : nullptr;
        const bool older_schema_ok = be.status == Status::ok && r.status == Status::upgraded
                                     && cs != nullptr && cs->is_number() && cs->as_number() >= 1
                                     && cs->as_number() < schema_version;
        if (!older_schema_ok && r.status != be.status)
            return bad(where + " (" + be.id + "): recorded status " + to_string(be.status) + " but the content is "
                       + to_string(r.status));
        if (const json::Value* nm = e.find("name"); nm != nullptr && !nm->is_null()) {
            if (!nm->is_string() || !loadable(r.status) || nm->as_string() != p.name)
                return bad(where + " (" + be.id + "): recorded name does not match the content");
        }
        if (loadable(r.status)) {
            be.name = p.name;
            be.revision = p.revision;
            if (const json::Value* v = p.raw.find("schema_version"); v != nullptr && v->is_number())
                be.schema = static_cast<int>(v->as_number());
            for (const std::string& other : names)
                if (same_name(other, p.name))
                    return bad(where + " (" + be.id + "): duplicate preset name '" + p.name + "'");
            names.push_back(p.name);
        }
        b.entries.push_back(std::move(be));
    }
    for (const json::Value& x : excluded->items()) {
        const json::Value* file = x.is_object() ? x.find("file") : nullptr;
        const json::Value* reason = x.is_object() ? x.find("reason") : nullptr;
        if (file == nullptr || !file->is_string() || file->as_string().size() != 37
            || file->as_string().compare(32, 5, ".json") != 0 || !valid_id(file->as_string().substr(0, 32))
            || reason == nullptr || !reason->is_string() || !one_line(reason->as_string())
            || reason->as_string().size() > 200)
            return bad("excluded: unsafe or invalid record");
        const std::string id = file->as_string().substr(0, 32);
        if (!ids.insert(id).second)
            return bad("excluded: duplicate file " + id);
        b.excluded.push_back({id, reason->as_string()});
    }
    const auto by_id = [](const auto& x, const auto& y) { return x.id < y.id; };
    if (!std::is_sorted(b.entries.begin(), b.entries.end(), by_id)
        || !std::is_sorted(b.excluded.begin(), b.excluded.end(), by_id))
        return bad("entries are not in canonical order (modified)");
    const json::Value* manifest = doc.find("manifest_sha256");
    if (manifest == nullptr || !manifest->is_string() || manifest->as_string() != manifest_digest(b))
        return bad("manifest checksum mismatch: entries were added, removed or changed");
    if (const auto s = parse_selection(b.startup); s && s->kind == "custom") {
        const auto it = std::find_if(b.entries.begin(), b.entries.end(),
                                     [&](const BackupEntry& e) { return e.id == s->name; });
        if (it == b.entries.end() || !loadable(it->status))
            res.warnings.push_back("the backup's startup preset (" + b.startup
                                   + ") is not a loadable preset in the backup; restoring it uses Neutral");
    }
    if (progress)
        static_cast<void>(progress(Stage::verifying, entries->items().size(), entries->items().size()));
    res.ok = true;
    return res;
}

// ---------------------------------------------------------------- restore plan

std::size_t RestorePlan::count(std::string_view action) const
{
    return static_cast<std::size_t>(
        std::count_if(items.begin(), items.end(), [&](const RestoreItem& i) { return i.action == action; }));
}

std::vector<const RestoreItem*> RestorePlan::omitted() const
{
    std::vector<const RestoreItem*> out;
    for (const RestoreItem& i : items)
        if (i.action == "omitted")
            out.push_back(&i);
    return out;
}

namespace detail {

RestorePlan restore_against(const LibraryScan& scan, const Backup& backup, const RestoreOptions& options)
{
    RestorePlan plan;
    plan.options = options;
    plan.fingerprint = fingerprint_of(scan);
    const bool replace_mode = options.mode == RestoreMode::replace;

    // The local library.
    struct Local {
        const RawFile* file{nullptr};
        Status status{Status::invalid};
        std::string name;
    };
    std::map<std::string, Local> local;
    for (const RawFile& f : scan.files) {
        Local l;
        l.file = &f;
        if (f.result == control::ReadResult::ok) {
            Preset p;
            l.status = parse_preset(f.bytes, f.id, p).status;
            if (loadable(l.status))
                l.name = p.name;
        } else {
            plan.not_managed.push_back(f.id + ".json (" + reason_of(f) + ")");
        }
        local.emplace(f.id, std::move(l));
    }
    plan.startup_before = startup_of(scan, nullptr);

    // Names in use afterwards (for renaming): local presets that stay, and
    // the backup's names.
    std::set<std::string> backup_ids;
    for (const BackupEntry& e : backup.entries)
        backup_ids.insert(e.id);
    std::vector<std::string> taken;
    for (const auto& [id, l] : local)
        if (!l.name.empty() && (!replace_mode || backup_ids.count(id) != 0 || l.file->result != control::ReadResult::ok))
            taken.push_back(l.name);
    const auto is_taken = [&](const std::string& n) {
        return std::any_of(taken.begin(), taken.end(), [&](const std::string& t) { return same_name(t, n); });
    };
    const auto restored_name = [&](const std::string& base) {
        for (int n = 1; n < 1000; ++n) {
            const std::string suffix = n == 1 ? " (restored)" : " (restored " + std::to_string(n) + ")";
            std::string head = base;
            while (!head.empty() && !validate_name(trim(head + suffix)).empty()) {
                head.pop_back();
                while (!head.empty() && (static_cast<unsigned char>(head.back()) & 0xC0) == 0x80)
                    head.pop_back();
                if (!head.empty() && static_cast<unsigned char>(head.back()) >= 0xC0)
                    head.pop_back();
            }
            const std::string cand = trim(head) + suffix;
            if (validate_name(cand).empty() && !is_taken(cand))
                return cand;
        }
        return std::string{};
    };
    // Rewrites a loadable entry under a new id / name (never an unparsed one).
    const auto rewrite = [](const BackupEntry& e, const std::string& id, const std::string& name) {
        Preset p;
        static_cast<void>(parse_preset(e.content, e.id, p));
        p.id = id;
        p.name = name;
        return serialize(p);
    };

    for (const BackupEntry& e : backup.entries) {
        RestoreItem it;
        it.id = e.id;
        it.name = e.name;
        it.status = to_string(e.status);
        it.final_id = e.id;
        it.final_name = e.name;
        const auto lit = local.find(e.id);
        const bool valid = loadable(e.status);
        if (lit != local.end()) {
            const Local& l = lit->second;
            if (l.file->result != control::ReadResult::ok) {
                it.action = "omitted";
                it.reason = "conflict_kept_local";   // an unsafe local file is never touched
            } else if (l.file->bytes == e.content) {
                it.action = "already_present";
            } else if (replace_mode || options.on_conflict == ConflictPolicy::use_backup) {
                it.action = "replace";
                it.bytes = e.content;
            } else if (options.on_conflict == ConflictPolicy::keep_local) {
                it.action = "omitted";
                it.reason = "conflict_kept_local";
            } else if (!valid) {
                it.action = "omitted";
                it.reason = "conflict_unrewritable";
            } else {
                it.action = "keep_both";
                it.final_id = new_id();
                it.final_name = restored_name(e.name);
                if (it.final_name.empty()) {
                    it.action = "omitted";
                    it.reason = "skipped_by_policy";
                } else {
                    taken.push_back(it.final_name);
                    it.bytes = rewrite(e, it.final_id, it.final_name);
                    plan.warnings.push_back("'" + e.name + "' restored as '" + it.final_name + "' (new id "
                                            + it.final_id + ")");
                }
            }
        } else if (!valid) {
            it.action = "add_readonly";
            it.bytes = e.content;
        } else if (!replace_mode && is_taken(e.name)) {
            // Same name, other id.
            if (options.on_conflict == ConflictPolicy::keep_local) {
                it.action = "omitted";
                it.reason = "skipped_by_policy";
            } else {
                it.final_name = restored_name(e.name);
                if (it.final_name.empty()) {
                    it.action = "omitted";
                    it.reason = "skipped_by_policy";
                } else {
                    it.action = "add";
                    it.reason = "renamed";
                    taken.push_back(it.final_name);
                    it.bytes = rewrite(e, e.id, it.final_name);
                    plan.warnings.push_back("'" + e.name + "' restored as '" + it.final_name + "' (name in use)");
                }
            }
        } else {
            it.action = "add";
            it.bytes = e.content;
            if (!replace_mode)
                taken.push_back(e.name);
        }
        plan.items.push_back(std::move(it));
    }
    for (const BackupExcluded& x : backup.excluded) {
        RestoreItem it;
        it.id = x.id;
        it.action = "omitted";
        it.reason = "excluded_at_backup";
        it.status = x.reason;
        plan.items.push_back(std::move(it));
    }
    if (replace_mode) {
        for (const auto& [id, l] : local) {
            if (backup_ids.count(id) != 0 || l.file->result != control::ReadResult::ok)
                continue;
            RestoreItem it;
            it.id = id;
            it.name = l.name;
            it.status = to_string(l.status);
            it.action = "remove";
            plan.items.push_back(std::move(it));
        }
    }

    // The final state of every id (for the startup check).
    std::map<std::string, Status> final_status;
    for (const auto& [id, l] : local)
        if (l.file->result == control::ReadResult::ok)
            final_status[id] = l.status;
    std::map<std::string, std::string> remap;
    for (const RestoreItem& i : plan.items) {
        const BackupEntry* e = nullptr;
        for (const BackupEntry& be : backup.entries)
            if (be.id == i.id)
                e = &be;
        if (i.action == "remove")
            final_status.erase(i.id);
        else if (e != nullptr && (i.action == "add" || i.action == "add_readonly" || i.action == "replace"
                                  || i.action == "keep_both"))
            final_status[i.final_id] = e->status;
        if (i.action == "keep_both")
            remap[i.id] = i.final_id;
    }
    // Startup.
    std::string want = (replace_mode || options.startup == StartupPolicy::backup) ? backup.startup : plan.startup_before;
    if (const auto s = parse_selection(want); s && s->kind == "custom") {
        if (const auto r = remap.find(s->name); r != remap.end() && want == backup.startup) {
            plan.warnings.push_back("startup follows the restored copy: custom:" + r->second);
            want = "custom:" + r->second;
        }
        const auto sel = parse_selection(want);
        const auto f = final_status.find(sel->name);
        if (f == final_status.end() || !loadable(f->second)) {
            plan.warnings.push_back("startup preset " + want + " will not be a loadable preset: startup becomes Neutral");
            want = "neutral";
        }
    }
    plan.startup_after = want;

    plan.needs_snapshot = plan.count("replace") + plan.count("remove") > 0;
    plan.exact = replace_mode && backup.excluded.empty() && plan.omitted().empty() && plan.not_managed.empty()
                 && plan.startup_after == backup.startup
                 && std::none_of(plan.items.begin(), plan.items.end(),
                                 [](const RestoreItem& i) {
                                     return i.action != "remove" && (i.final_id != i.id || i.reason == "renamed");
                                 });
    return plan;
}

} // namespace detail

OpResult plan_restore(const PresetStore& store, const Backup& backup, const RestoreOptions& options, RestorePlan& out)
{
    LibraryScan scan;
    if (OpResult r = store.scan(scan); !r.ok)
        return r;
    out = detail::restore_against(scan, backup, options);
    return {};
}

} // namespace ciayn::presets
