// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/transfer.hpp>

#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/digest.hpp>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

// UTF-8 safe prefix of at most `max_cp` code points.
std::string prefix_code_points(const std::string& s, std::size_t max_cp)
{
    std::size_t cp = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4;
        if (cp == max_cp)
            break;
        i += len;
        ++cp;
    }
    return trim(s.substr(0, std::min(i, s.size())));
}

std::size_t code_point_count(const std::string& s)
{
    std::size_t n = 0;
    for (const char c : s)
        n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
    return n;
}

bool name_taken(const LibraryScan& scan, const std::string& name, const std::string& except_id)
{
    for (const RawFile& f : scan.files) {
        if (f.id == except_id || f.result != control::ReadResult::ok)
            continue;
        Preset p;
        const ParseResult r = parse_preset(f.bytes, f.id, p);
        if ((r.status == Status::ok || r.status == Status::upgraded) && same_name(p.name, name))
            return true;
    }
    return false;
}

std::string free_name(const LibraryScan& scan, const std::string& base, const std::string& except_id)
{
    for (int n = 1; n < 1000; ++n) {
        const std::string suffix = n == 1 ? " (imported)" : " (imported " + std::to_string(n) + ")";
        const std::string head = prefix_code_points(base, max_name_chars - code_point_count(suffix));
        const std::string candidate = head + suffix;
        if (validate_name(candidate).empty() && !name_taken(scan, candidate, except_id))
            return candidate;
    }
    return {};
}

std::vector<std::string> non_neutral_summary(const control::ChainConfig& c)
{
    std::vector<std::string> out;
    const json::Value mine = control::config_json(c);
    const json::Value neutral = control::config_json(*factory_config("neutral"));
    for (const auto& [k, v] : mine.members()) {
        const json::Value* n = neutral.find(k);
        const std::string dv = v.dump();
        if (n == nullptr || n->dump() != dv)
            out.push_back(k + ": " + dv);
    }
    return out;
}

} // namespace

const char* to_string(Stage s) noexcept
{
    switch (s) {
    case Stage::reading: return "reading";
    case Stage::hashing: return "hashing";
    case Stage::verifying: return "verifying";
    case Stage::snapshot: return "snapshot";
    case Stage::staging: return "staging";
    case Stage::applying: return "applying";
    case Stage::cleanup: return "cleanup";
    }
    return "?";
}

const char* to_string(ImportStatus s) noexcept
{
    switch (s) {
    case ImportStatus::ready: return "ready";
    case ImportStatus::needs_migration: return "needs_migration";
    case ImportStatus::already_present: return "already_present";
    case ImportStatus::conflict: return "conflict";
    case ImportStatus::incompatible: return "incompatible";
    case ImportStatus::corrupted: return "corrupted";
    }
    return "?";
}

int compare_versions(std::string_view a, std::string_view b) noexcept
{
    while (!a.empty() || !b.empty()) {
        unsigned long x = 0, y = 0;
        while (!a.empty() && a.front() >= '0' && a.front() <= '9') {
            x = x * 10 + static_cast<unsigned long>(a.front() - '0');
            a.remove_prefix(1);
        }
        while (!b.empty() && b.front() >= '0' && b.front() <= '9') {
            y = y * 10 + static_cast<unsigned long>(b.front() - '0');
            b.remove_prefix(1);
        }
        if (x != y)
            return x < y ? -1 : 1;
        // Skip one separator (or any other character) on each side.
        if (!a.empty())
            a.remove_prefix(1);
        if (!b.empty())
            b.remove_prefix(1);
    }
    return 0;
}

OpResult read_input(const std::string& path, std::size_t max_bytes, std::string& out)
{
    out.clear();
    if (path.empty())
        return fail("invalid_value", "no file given");
    control::Fd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY));
    if (!fd.valid()) {
        if (errno == ENOENT)
            return fail("not_found", path + ": no such file");
        if (errno == ELOOP)
            return fail("invalid_value", path + ": is a symbolic link (refused)");
        return fail("io_error", path + ": " + std::strerror(errno));
    }
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0)
        return fail("io_error", path + ": " + std::strerror(errno));
    if (!S_ISREG(st.st_mode))
        return fail("invalid_value", path + ": not a regular file (refused)");
    if (static_cast<std::uint64_t>(st.st_size) > max_bytes)
        return fail("invalid_value", path + ": larger than " + std::to_string(max_bytes) + " bytes");
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t got = 0;
    for (;;) {
        if (got == out.size())
            out.resize(out.size() + 1);   // probe for data beyond the reported size
        const ssize_t n = ::read(fd.get(), out.data() + got, out.size() - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            out.clear();
            return fail("io_error", path + ": " + std::strerror(errno));
        }
        if (n == 0)
            break;
        got += static_cast<std::size_t>(n);
        if (got > max_bytes) {
            out.clear();
            return fail("invalid_value", path + ": larger than " + std::to_string(max_bytes) + " bytes");
        }
    }
    out.resize(got);
    if (got != static_cast<std::size_t>(st.st_size)) {
        out.clear();
        return fail("io_error", path + ": changed while being read");
    }
    return {};
}

OpResult write_output(const std::string& path, std::string_view data, bool overwrite,
                      const control::WriteFault* fault)
{
    if (path.empty())
        return fail("invalid_value", "no output file given");
    const std::size_t slash = path.find_last_of('/');
    const std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
    const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (name.empty() || name == "." || name == "..")
        return fail("invalid_value", path + ": not a file name");
    control::Fd d(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!d.valid())
        return fail(errno == ENOENT ? "not_found" : "io_error", dir + ": " + std::strerror(errno));
    std::string error;
    bool exists = false;
    if (!control::write_atomic(d.get(), name, data,
                               overwrite ? control::WriteMode::replace : control::WriteMode::create_new, error,
                               &exists, fault))
        return exists ? fail("exists", path + " already exists") : fail("io_error", path + ": " + error);
    return {};
}

std::string fingerprint_of(const LibraryScan& scan)
{
    std::string canon = "ciayn-library 1\n";
    for (const RawFile& f : scan.files)
        canon += f.id + " " + (f.result == control::ReadResult::ok ? sha256_hex(f.bytes) : to_string(f.result)) + "\n";
    canon += "startup ";
    canon += scan.startup_result == control::ReadResult::ok ? sha256_hex(scan.startup_bytes)
                                                            : to_string(scan.startup_result);
    canon += "\n";
    return sha256_hex(canon);
}

OpResult PresetStore::fingerprint(std::string& out) const
{
    LibraryScan s;
    if (OpResult r = scan(s); !r.ok)
        return r;
    out = fingerprint_of(s);
    return {};
}

OpResult make_export(const PresetStore& store, const std::string& ref, std::string& text, std::string* name_out)
{
    json::Value doc;
    json::Value exp = json::Value::object();
    exp.set("format", export_format_name);
    exp.set("format_version", 1);
    exp.set("exported_at", now_utc());
    json::Value by = json::Value::object();
    by.set("app", "ciayn-audio");
    by.set("version", CIAYN_ENGINE_VERSION);
    exp.set("exported_by", std::move(by));
    if (is_factory(ref)) {
        Preset p;
        p.id = new_id();
        p.name = ref == "neutral" ? "Neutral (factory)" : "Demo (factory)";
        p.created = p.modified = now_utc();
        p.revision = 1;
        p.source.kind = "factory";
        p.source.preset = ref;
        p.config = *factory_config(ref);
        json::ParseError perr;
        if (!json::parse(serialize(p), doc, perr))
            return fail("io_error", "internal: factory export did not parse");
        exp.set("origin", "factory");
        exp.set("factory", ref);
        if (name_out != nullptr)
            *name_out = p.name;
    } else {
        std::string bytes;
        if (OpResult r = store.read_raw(ref, bytes); !r.ok)
            return r;
        Preset p;
        const ParseResult pr = parse_preset(bytes, ref, p);
        if (pr.status == Status::invalid || pr.status == Status::incompatible)
            return fail(pr.status == Status::invalid ? "invalid_value" : "incompatible",
                        "the stored preset cannot be exported: " + pr.error);
        doc = p.raw;   // exactly the stored document (unknown members, created_with ... kept)
        exp.set("origin", "custom");
        if (name_out != nullptr)
            *name_out = p.name;
    }
    doc.set("export", std::move(exp));
    text = doc.dump();
    text += '\n';
    return {};
}

namespace detail {

ImportPlan plan_against(const LibraryScan& scan, std::string_view text, const ImportOptions& options)
{
    ImportPlan plan;
    plan.fingerprint = fingerprint_of(scan);
    plan.action = "refuse";
    if (text.size() > max_import_bytes) {
        plan.error = "larger than " + std::to_string(max_import_bytes) + " bytes";
        return plan;
    }
    const ParseResult pr = parse_preset(text, "", plan.candidate, options.added);
    if (pr.status == Status::invalid) {
        plan.status = ImportStatus::corrupted;
        plan.error = pr.error;
        return plan;
    }
    if (pr.status == Status::incompatible) {
        plan.status = ImportStatus::incompatible;
        plan.error = pr.error;
        return plan;
    }
    const Preset& c = plan.candidate;
    plan.migration = pr.status == Status::upgraded;
    if (const json::Value* e = c.raw.find("export"); e != nullptr && e->is_object()) {
        if (const json::Value* o = e->find("origin"); o != nullptr && o->is_string())
            plan.origin = o->as_string();
        if (const json::Value* at = e->find("exported_at"); at != nullptr && at->is_string())
            plan.exported_at = at->as_string();
        if (const json::Value* by = e->find("exported_by"); by != nullptr && by->is_object())
            if (const json::Value* v = by->find("version"); v != nullptr && v->is_string())
                plan.exported_by = v->as_string();
        if (const json::Value* fv = e->find("format_version"); fv != nullptr && fv->is_number() && fv->as_number() > 1)
            plan.warnings.push_back("exported in a newer export format (version "
                                    + json::Value(fv->as_number()).dump() + "); only known members are used");
    }
    if (!plan.exported_by.empty() && compare_versions(plan.exported_by, CIAYN_ENGINE_VERSION) > 0)
        plan.warnings.push_back("made by a newer CiAYN (" + plan.exported_by + ")");
    for (const std::string& w : c.warnings)
        plan.warnings.push_back(w);
    plan.summary = non_neutral_summary(c.config);

    // Same id already in the library?
    plan.final_id = c.id;
    for (const RawFile& f : scan.files) {
        if (f.id != c.id)
            continue;
        Preset local;
        const bool readable = f.result == control::ReadResult::ok;
        const ParseResult lr = readable ? parse_preset(f.bytes, f.id, local) : ParseResult{};
        if (readable && (lr.status == Status::ok || lr.status == Status::upgraded) && local.name == c.name
            && local.description == c.description && control::same_config(local.config, c.config)) {
            plan.status = ImportStatus::already_present;
            plan.action = "none";
            plan.final_name = local.name;
            return plan;
        }
        plan.id_conflict = true;
        plan.final_id = new_id();
    }

    // Name.
    if (!options.name.empty()) {
        const std::string n = trim(options.name);
        if (std::string why = validate_name(n); !why.empty()) {
            plan.status = ImportStatus::conflict;
            plan.error = why;
            return plan;
        }
        if (name_taken(scan, n, {})) {
            plan.status = ImportStatus::conflict;
            plan.name_conflict = true;
            plan.error = "a preset named '" + n + "' already exists";
            return plan;
        }
        plan.final_name = n;
    } else if (name_taken(scan, c.name, {})) {
        plan.name_conflict = true;
        if (options.on_conflict == NamePolicy::skip) {
            plan.status = ImportStatus::conflict;
            plan.action = "skip";
            plan.final_name = c.name;
            return plan;
        }
        plan.final_name = free_name(scan, c.name, {});
        if (plan.final_name.empty()) {
            plan.status = ImportStatus::conflict;
            plan.error = "no free name for '" + c.name + "'";
            return plan;
        }
    } else {
        plan.final_name = c.name;
    }
    plan.status = plan.name_conflict || plan.id_conflict ? ImportStatus::conflict
                  : plan.migration                       ? ImportStatus::needs_migration
                                                         : ImportStatus::ready;
    plan.action = "create";
    return plan;
}

OpResult imported_document(const ImportPlan& plan, std::string& text)
{
    if (!plan.importable())
        return fail("invalid_value", "nothing to import");
    Preset p = plan.candidate;
    json::Value raw = json::Value::object();
    json::Value exp;   // null unless an export
    for (const auto& [k, v] : p.raw.members()) {
        if (k == "export")
            exp = v;
        else if (k != "imported")
            raw.set(k, v);
    }
    json::Value imp = json::Value::object();
    imp.set("at", now_utc());
    json::Value by = json::Value::object();
    by.set("app", "ciayn-audio");
    by.set("version", CIAYN_ENGINE_VERSION);
    imp.set("by", std::move(by));
    imp.set("original_id", p.id);
    imp.set("original_name", p.name);
    imp.set("export", std::move(exp));
    raw.set("imported", std::move(imp));
    p.raw = std::move(raw);
    p.id = plan.final_id;
    p.name = plan.final_name;
    p.revision = 1;
    p.modified = now_utc();
    text = serialize(p);
    if (text.size() > max_file_bytes)
        return fail("invalid_value", "the imported preset would be larger than " + std::to_string(max_file_bytes)
                                         + " bytes");
    // The stored document must read back as the same preset.
    Preset back;
    const ParseResult r = parse_preset(text, p.id, back);
    if ((r.status != Status::ok && r.status != Status::upgraded) || !control::same_config(back.config, p.config))
        return fail("invalid_value", "internal: the imported preset does not read back (" + r.error + ")");
    return {};
}

} // namespace detail

OpResult PresetStore::import_preset(std::string_view text, const ImportOptions& options,
                                    const std::string& expected_fingerprint_in, ImportPlan& plan, Preset& out)
{
    const std::string expected_fingerprint = expected_fingerprint_in;   // may alias plan.fingerprint
    control::DirLock lock;
    if (OpResult r = lock_exclusive(lock); !r.ok)
        return r;
    if (OpResult r = recover_u(); !r.ok)
        return r;
    LibraryScan scan;
    if (OpResult r = scan_u(scan); !r.ok)
        return r;
    plan = detail::plan_against(scan, text, options);
    if (!expected_fingerprint.empty() && plan.fingerprint != expected_fingerprint)
        return fail("conflict", "the preset library changed since the preview; review the import again");
    if (plan.action == "none")
        return {};   // already present: nothing written
    if (!plan.importable())
        return fail(plan.status == ImportStatus::incompatible ? "incompatible"
                    : plan.action == "skip"                   ? "exists"
                                                              : "invalid_value",
                    plan.error.empty() ? "a preset named '" + plan.final_name + "' already exists" : plan.error);
    std::string doc;
    if (OpResult r = detail::imported_document(plan, doc); !r.ok)
        return r;
    std::string error;
    bool exists = false;
    const control::WriteFault* f = faults.preset_write.step != 0 ? &faults.preset_write : nullptr;
    if (!control::write_atomic(dir_.get(), plan.final_id + ".json", doc, control::WriteMode::create_new, error,
                               &exists, f))
        return fail(exists ? "exists" : "io_error", error);
    return read_u(plan.final_id, out);
}

ImportPlan plan_import(const PresetStore& store, std::string_view text, const ImportOptions& options)
{
    LibraryScan scan;
    if (OpResult r = store.scan(scan); !r.ok) {
        ImportPlan plan;
        plan.action = "refuse";
        plan.status = ImportStatus::conflict;
        plan.error = r.message;
        plan.code = r.code;
        return plan;
    }
    return detail::plan_against(scan, text, options);
}

} // namespace ciayn::presets
