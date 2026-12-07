// SPDX-License-Identifier: GPL-3.0-or-later
// ciayn-presets: manage CiAYN user presets (M17) from the command line.
//
//   ciayn-presets [--preset-dir DIR] [--json] <command> ...
//
//   list
//   show ID|NAME|neutral|demo
//   validate FILE
//   save --name N [--description D] --values JSON|- [--source factory:NAME|custom:ID] [--rate HZ]
//   update ID --revision R --values JSON|-
//   rename ID --revision R --name N [--description D]
//   duplicate ID|NAME|neutral|demo --name N
//   delete ID [--revision R] [--startup-replacement neutral|demo|custom:ID]
//   startup [get | set neutral|demo|custom:ID]
//   export ID|NAME|neutral|demo --output FILE [--force]                     (M18)
//   import FILE [--name N] [--on-conflict rename|skip] [--dry-run]
//   backup --output FILE [--force]
//   verify-backup FILE [restore options: also previews the restore]
//   restore FILE [--mode merge|replace] [--on-conflict keep-local|keep-both|use-backup]
//                [--startup keep|backup] [--dry-run] [--yes]
//   recover
//
// --values is a complete parameter set: an object with every parameter id
// of get_parameters (as `show --json` prints under "parameters").
//
// Exit status: 0 success, 1 operation failed (conflict, I/O, not found,
// busy, confirmation missing, ...), 2 usage or validation error (including
// an invalid or incompatible preset file to import), 3 integrity failure
// (a corrupted, truncated or tampered backup). With --json, stdout carries one JSON
// object: {"ok":true,...} or {"ok":false,"error":{"code","message"}}.
//
// Qt-free; never talks to the engine (tools/ciayn-ctl does that).

#include <ciayn/control/json.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/backup.hpp>
#include <ciayn/presets/preset_store.hpp>
#include <ciayn/presets/transfer.hpp>

#include <atomic>
#include <csignal>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#ifndef CIAYN_VERSION
#define CIAYN_VERSION "unknown"
#endif

namespace {

namespace json = ciayn::control::json;
using ciayn::control::ChainConfig;
using namespace ciayn::presets;

bool g_json = false;

int usage(const std::string& why = {})
{
    if (!why.empty())
        std::cerr << "ciayn-presets: " << why << "\n\n";
    std::cerr <<
        "usage: ciayn-presets [--preset-dir DIR] [--json] <command> ...\n"
        "       ciayn-presets --version\n"
        "\n"
        "  list\n"
        "  show ID|NAME|neutral|demo\n"
        "  validate FILE\n"
        "  save --name N [--description D] --values JSON|- [--source factory:NAME|custom:ID] [--rate HZ]\n"
        "  update ID --revision R --values JSON|-\n"
        "  rename ID --revision R --name N [--description D]\n"
        "  duplicate ID|NAME|neutral|demo --name N\n"
        "  delete ID [--revision R] [--startup-replacement neutral|demo|custom:ID]\n"
        "  startup [get | set neutral|demo|custom:ID]\n"
        "  export ID|NAME|neutral|demo --output FILE [--force]\n"
        "  import FILE [--name N] [--on-conflict rename|skip] [--dry-run]\n"
        "  backup --output FILE [--force]\n"
        "  verify-backup FILE\n"
        "  restore FILE [--mode merge|replace] [--on-conflict keep-local|keep-both|use-backup]\n"
        "               [--startup keep|backup] [--dry-run] [--yes]\n"
        "  recover\n"
        "\n"
        "Default DIR: $XDG_CONFIG_HOME/CiAYN/presets (~/.config/CiAYN/presets).\n"
        "Exit status: 0 ok, 1 operation failed, 2 usage / validation error,\n"
        "3 backup integrity failure.\n";
    return 2;
}

int exit_code(const std::string& code)
{
    if (code == "integrity")
        return 3;
    return code == "invalid_value" || code == "bad_request" || code == "unknown_parameter" || code == "out_of_range"
            || code == "usage" || code == "corrupted"
        ? 2
        : 1;
}

std::atomic<bool> g_interrupted{false};

int fail(const std::string& code, const std::string& message)
{
    if (g_json) {
        json::Value o = json::Value::object();
        o.set("ok", false);
        json::Value e = json::Value::object();
        e.set("code", code);
        e.set("message", message);
        o.set("error", std::move(e));
        std::cout << o.dump() << '\n';
    } else {
        std::cerr << "ciayn-presets: " << message << '\n';
    }
    return exit_code(code);
}

int fail(const OpResult& r)
{
    return fail(r.code.empty() ? "io_error" : r.code, r.message);
}

int print_ok(json::Value o, const std::string& text)
{
    if (g_json) {
        json::Value out = json::Value::object();
        out.set("ok", true);
        for (const auto& [k, v] : o.members())
            out.set(k, v);
        std::cout << out.dump() << '\n';
    } else if (!text.empty()) {
        std::cout << text;
    }
    return 0;
}

json::Value meta_json(const Preset& p, Status status, const std::string& startup_text)
{
    json::Value o = json::Value::object();
    o.set("kind", "custom");
    o.set("id", p.id);
    o.set("name", p.name);
    o.set("description", p.description);
    o.set("status", to_string(status));
    o.set("revision", p.revision);
    o.set("created", p.created);
    o.set("modified", p.modified);
    o.set("upgraded", p.upgraded);
    json::Value w = json::Value::array();
    for (const auto& x : p.warnings)
        w.push(x);
    o.set("warnings", std::move(w));
    json::Value src = json::Value();
    if (p.source.kind == "factory") {
        src = json::Value::object();
        src.set("kind", "factory");
        src.set("preset", p.source.preset);
    } else if (p.source.kind == "custom") {
        src = json::Value::object();
        src.set("kind", "custom");
        src.set("id", p.source.id);
        src.set("name", p.source.name);
    }
    o.set("source", std::move(src));
    o.set("startup", startup_text == "custom:" + p.id);
    return o;
}

// Reads a whole file (or stdin for "-"), at most max_file_bytes.
std::optional<std::string> read_input(const std::string& arg, std::string& error)
{
    std::string text;
    if (arg == "-") {
        text.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
    } else {
        text = arg;
    }
    if (text.size() > max_file_bytes) {
        error = "values larger than 64 KiB";
        return std::nullopt;
    }
    return text;
}

// Complete parameter set -> configuration (validated, rate-independent).
std::optional<ChainConfig> parse_values(const std::string& text, std::string& code, std::string& error)
{
    json::Value v;
    json::ParseError pe;
    if (!json::parse(text, v, pe)) {
        code = "invalid_value";
        error = "--values is not valid JSON (byte " + std::to_string(pe.offset) + "): " + pe.message;
        return std::nullopt;
    }
    // Accept the "parameters" member of `show --json` output as well.
    if (v.is_object() && v.find("parameters") != nullptr && v.find("parameters")->is_object())
        v = *v.find("parameters");
    ChainConfig cfg;
    if (auto e = ciayn::control::parse_parameter_set(v, true, cfg)) {
        code = e->code;
        error = e->message;
        return std::nullopt;
    }
    if (std::string why = ciayn::control::check_config(cfg, 0); !why.empty()) {
        code = "invalid_value";
        error = why;
        return std::nullopt;
    }
    return cfg;
}

std::optional<std::uint64_t> parse_revision(const std::string& s)
{
    if (s.empty() || s.size() > 15 || s.find_first_not_of("0123456789") != std::string::npos)
        return std::nullopt;
    const std::uint64_t v = std::strtoull(s.c_str(), nullptr, 10);
    if (v == 0)
        return std::nullopt;
    return v;
}

// Options after the command: --key value pairs plus positionals.
struct Args {
    std::vector<std::string> pos;
    std::vector<std::pair<std::string, std::string>> opts;
    [[nodiscard]] const std::string* get(const std::string& k) const
    {
        for (const auto& [a, b] : opts)
            if (a == k)
                return &b;
        return nullptr;
    }
};

std::string startup_text(const PresetStore& store)
{
    Selection sel;
    if (store.is_open() && store.startup(sel).ok)
        return sel.text();
    return "neutral";
}

// Resolves an id or a (case-insensitive) name among the custom presets.
std::optional<std::string> find_custom(const PresetStore& store, const std::string& key)
{
    if (valid_id(key))
        return key;
    for (const Entry& e : store.list())
        if ((e.status == Status::ok || e.status == Status::upgraded) && same_name(e.preset.name, key))
            return e.id;
    return std::nullopt;
}

int cmd_list(const PresetStore& store)
{
    const std::string st = startup_text(store);
    json::Value list = json::Value::array();
    std::string text;
    for (const char* f : {"neutral", "demo"}) {
        json::Value o = json::Value::object();
        o.set("kind", "factory");
        o.set("name", f);
        o.set("status", "ok");
        o.set("startup", st == f);
        list.push(std::move(o));
        text += std::string(st == f ? "* " : "  ") + "factory  " + f + "\n";
    }
    std::vector<Entry> entries;
    if (store.is_open()) {
        if (OpResult r = store.list(entries); !r.ok)
            return fail(r);
    }
    if (store.is_open()) {
        for (const Entry& e : entries) {
            if (e.status == Status::ok || e.status == Status::upgraded) {
                list.push(meta_json(e.preset, e.status, st));
                text += std::string(st == "custom:" + e.id ? "* " : "  ") + "custom   " + e.preset.name + "  ["
                    + e.id + ", rev " + std::to_string(e.preset.revision) + "]"
                    + (e.status == Status::upgraded ? " (upgraded)" : "")
                    + (e.preset.warnings.empty() ? "" : " (" + e.preset.warnings.front() + ")") + "\n";
            } else {
                json::Value o = json::Value::object();
                o.set("kind", "custom");
                o.set("id", e.id);
                o.set("status", to_string(e.status));
                o.set("error", e.error);
                o.set("startup", st == "custom:" + e.id);
                list.push(std::move(o));
                text += "  " + std::string(to_string(e.status)) + "  " + e.id + ": " + e.error + "\n";
            }
        }
    }
    json::Value out = json::Value::object();
    out.set("dir", store.dir());
    out.set("startup", st);
    out.set("presets", std::move(list));
    return print_ok(std::move(out), text + "(* = startup preset)\n");
}

std::string params_text(const ChainConfig& c)
{
    std::string text;
    const json::Value params = ciayn::control::config_json(c);
    for (const auto& [k, v] : params.members())
        text += "  " + k + " = " + v.dump() + "\n";
    return text;
}

int cmd_show(const PresetStore& store, const Args& a)
{
    if (a.pos.size() != 1)
        return usage("show needs one ID, NAME, neutral or demo");
    const std::string& key = a.pos[0];
    json::Value out = json::Value::object();
    if (is_factory(key)) {
        const ChainConfig c = *factory_config(key);
        out.set("kind", "factory");
        out.set("name", key);
        out.set("startup", startup_text(store) == key);
        out.set("parameters", ciayn::control::config_json(c));
        return print_ok(std::move(out), "factory preset " + key + " (read-only)\n" + params_text(c));
    }
    if (!store.is_open())
        return fail("not_found", "no preset directory");
    const auto id = find_custom(store, key);
    if (!id)
        return fail("not_found", "no preset named '" + key + "'");
    Preset p;
    if (OpResult r = store.read(*id, p); !r.ok)
        return fail(r);
    out = meta_json(p, p.upgraded ? Status::upgraded : Status::ok, startup_text(store));
    out.set("parameters", ciayn::control::config_json(p.config));
    std::string text = p.name + "  [" + p.id + ", revision " + std::to_string(p.revision) + "]\n";
    if (!p.description.empty())
        text += p.description + "\n";
    text += "modified " + p.modified + "\n";
    for (const auto& w : p.warnings)
        text += "warning: " + w + "\n";
    return print_ok(std::move(out), text + params_text(p.config));
}

int cmd_validate(const Args& a)
{
    if (a.pos.size() != 1)
        return usage("validate needs one FILE");
    const std::string& path = a.pos[0];
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return fail("io_error", path + ": " + std::strerror(errno));
    std::string text;
    char buf[8192];
    ssize_t n = 0;
    bool too_big = false;
    while ((n = ::read(fd, buf, sizeof buf)) > 0) {
        text.append(buf, static_cast<std::size_t>(n));
        if (text.size() > max_file_bytes) {
            too_big = true;
            break;
        }
    }
    ::close(fd);
    if (too_big)
        return fail("invalid_value", path + ": larger than 64 KiB");
    Preset p;
    const ParseResult r = parse_preset(text, "", p);
    if (r.status == Status::invalid || r.status == Status::incompatible)
        return fail("invalid_value", path + ": " + to_string(r.status) + ": " + r.error);
    json::Value out = meta_json(p, r.status, "");
    std::string t = path + ": " + to_string(r.status) + " ('" + p.name + "')\n";
    for (const auto& w : p.warnings)
        t += "warning: " + w + "\n";
    return print_ok(std::move(out), t);
}

int cmd_save(PresetStore& store, const Args& a)
{
    const std::string* name = a.get("--name");
    const std::string* values = a.get("--values");
    if (name == nullptr || values == nullptr || !a.pos.empty())
        return usage("save needs --name and --values");
    std::string err, code;
    const auto text = read_input(*values, err);
    if (!text)
        return fail("invalid_value", err);
    const auto cfg = parse_values(*text, code, err);
    if (!cfg)
        return fail(code, err);
    Source src;
    if (const std::string* s = a.get("--source")) {
        const auto sel = parse_selection(*s);
        if (!sel)
            return usage("--source must be neutral, demo, factory:NAME or custom:ID");
        if (sel->kind == "factory") {
            src.kind = "factory";
            src.preset = sel->name;
        } else {
            src.kind = "custom";
            src.id = sel->name;
            Preset from;
            if (store.read(sel->name, from).ok)
                src.name = from.name;
        }
    }
    std::uint32_t rate = 0;
    if (const std::string* r = a.get("--rate")) {
        const auto v = parse_revision(*r);
        if (!v || *v > 768000)
            return usage("--rate must be a sample rate in Hz");
        rate = static_cast<std::uint32_t>(*v);
    }
    const std::string* desc = a.get("--description");
    Preset out;
    if (OpResult r = store.create(trim(*name), desc != nullptr ? *desc : "", *cfg, src, rate, out); !r.ok)
        return fail(r);
    return print_ok(meta_json(out, Status::ok, startup_text(store)),
                    "saved '" + out.name + "' as " + out.id + " (revision " + std::to_string(out.revision) + ")\n");
}

int cmd_update(PresetStore& store, const Args& a)
{
    const std::string* rev = a.get("--revision");
    const std::string* values = a.get("--values");
    if (a.pos.size() != 1 || rev == nullptr || values == nullptr)
        return usage("update needs ID, --revision and --values");
    const auto r = parse_revision(*rev);
    if (!r)
        return usage("--revision must be a positive integer");
    std::string err, code;
    const auto text = read_input(*values, err);
    if (!text)
        return fail("invalid_value", err);
    const auto cfg = parse_values(*text, code, err);
    if (!cfg)
        return fail(code, err);
    Preset out;
    if (OpResult o = store.update(a.pos[0], *r, *cfg, out); !o.ok)
        return fail(o);
    return print_ok(meta_json(out, Status::ok, startup_text(store)),
                    "updated '" + out.name + "' (revision " + std::to_string(out.revision) + ")\n");
}

int cmd_rename(PresetStore& store, const Args& a)
{
    const std::string* rev = a.get("--revision");
    const std::string* name = a.get("--name");
    if (a.pos.size() != 1 || rev == nullptr || name == nullptr)
        return usage("rename needs ID, --revision and --name");
    const auto r = parse_revision(*rev);
    if (!r)
        return usage("--revision must be a positive integer");
    Preset out;
    if (OpResult o = store.rename(a.pos[0], *r, trim(*name), a.get("--description"), out); !o.ok)
        return fail(o);
    return print_ok(meta_json(out, Status::ok, startup_text(store)),
                    "renamed to '" + out.name + "' (revision " + std::to_string(out.revision) + ")\n");
}

int cmd_duplicate(PresetStore& store, const Args& a)
{
    const std::string* name = a.get("--name");
    if (a.pos.size() != 1 || name == nullptr)
        return usage("duplicate needs a source and --name");
    std::string from = a.pos[0];
    if (!is_factory(from)) {
        const auto id = find_custom(store, from);
        if (!id)
            return fail("not_found", "no preset named '" + from + "'");
        from = *id;
    }
    Preset out;
    if (OpResult o = store.duplicate(from, trim(*name), out); !o.ok)
        return fail(o);
    return print_ok(meta_json(out, Status::ok, startup_text(store)),
                    "duplicated as '" + out.name + "' (" + out.id + ")\n");
}

int cmd_delete(PresetStore& store, const Args& a)
{
    if (a.pos.size() != 1)
        return usage("delete needs one ID");
    std::uint64_t rev = 0;
    if (const std::string* r = a.get("--revision")) {
        const auto v = parse_revision(*r);
        if (!v)
            return usage("--revision must be a positive integer");
        rev = *v;
    }
    const std::string* repl = a.get("--startup-replacement");
    const RemoveResult r = store.remove(a.pos[0], rev, repl != nullptr ? *repl : "");
    if (!r.ok) {
        if (g_json) {
            json::Value o = json::Value::object();
            o.set("ok", false);
            json::Value e = json::Value::object();
            e.set("code", r.code);
            e.set("message", r.message);
            o.set("error", std::move(e));
            o.set("deleted", r.deleted);
            o.set("startup", r.startup.empty() ? startup_text(store) : r.startup);
            std::cout << o.dump() << '\n';
            return exit_code(r.code);
        }
        return fail(r);
    }
    json::Value out = json::Value::object();
    out.set("id", a.pos[0]);
    out.set("deleted", r.deleted);
    out.set("startup_changed", r.startup_changed);
    out.set("startup", r.startup);
    return print_ok(std::move(out), "deleted " + a.pos[0]
                                        + (r.startup_changed ? "; startup preset is now " + r.startup : "") + "\n");
}

int cmd_startup(PresetStore& store, const Args& a)
{
    if (a.pos.empty() || (a.pos.size() == 1 && a.pos[0] == "get")) {
        Selection sel;
        bool is_explicit = false;
        if (store.is_open()) {
            if (OpResult r = store.startup(sel, &is_explicit); !r.ok)
                return fail(r);
        } else {
            sel = *parse_selection("neutral");
        }
        json::Value out = json::Value::object();
        out.set("startup", sel.text());
        out.set("explicit", is_explicit);
        return print_ok(std::move(out), sel.text() + "\n");
    }
    if (a.pos.size() == 2 && a.pos[0] == "set") {
        if (OpResult r = store.set_startup(a.pos[1]); !r.ok)
            return fail(r);
        json::Value out = json::Value::object();
        out.set("startup", a.pos[1]);
        return print_ok(std::move(out), "startup preset: " + a.pos[1] + "\n");
    }
    return usage("startup [get | set SELECTION]");
}

// ---------------------------------------------------------------- M18

json::Value strings(const std::vector<std::string>& v)
{
    json::Value a = json::Value::array();
    for (const auto& x : v)
        a.push(x);
    return a;
}

std::optional<std::string> resolve_ref(const PresetStore& store, const std::string& key)
{
    if (is_factory(key))
        return key;
    if (!store.is_open())
        return std::nullopt;
    return find_custom(store, key);
}

bool flag(const Args& a, const char* f)
{
    return a.get(f) != nullptr;
}

int cmd_export(const PresetStore& store, const Args& a)
{
    const std::string* out = a.get("--output");
    if (a.pos.size() != 1 || out == nullptr)
        return usage("export needs ID, NAME, neutral or demo, and --output FILE");
    const auto ref = resolve_ref(store, a.pos[0]);
    if (!ref)
        return fail("not_found", "no preset named '" + a.pos[0] + "'");
    std::string text, name;
    if (OpResult r = make_export(store, *ref, text, &name); !r.ok)
        return fail(r);
    if (OpResult r = write_output(*out, text, flag(a, "--force")); !r.ok)
        return fail(r.code == "exists" ? "exists" : r.code,
                    r.message + (r.code == "exists" ? " (use --force to replace it)" : ""));
    json::Value o = json::Value::object();
    o.set("name", name);
    o.set("origin", is_factory(*ref) ? "factory" : "custom");
    o.set("file", *out);
    o.set("bytes", static_cast<std::uint64_t>(text.size()));
    return print_ok(std::move(o), "exported '" + name + "' to " + *out + "\n");
}

json::Value import_plan_json(const ImportPlan& p)
{
    json::Value o = json::Value::object();
    o.set("status", to_string(p.status));
    o.set("action", p.action);
    o.set("name", p.candidate.name);
    o.set("id", p.candidate.id);
    o.set("final_name", p.final_name);
    o.set("final_id", p.final_id);
    o.set("origin", p.origin);
    o.set("exported_by", p.exported_by);
    o.set("id_conflict", p.id_conflict);
    o.set("name_conflict", p.name_conflict);
    o.set("migration", p.migration);
    o.set("warnings", strings(p.warnings));
    o.set("summary", strings(p.summary));
    if (!p.error.empty())
        o.set("error", p.error);
    return o;
}

int cmd_import(PresetStore& store, const Args& a)
{
    if (a.pos.size() != 1)
        return usage("import needs one FILE");
    ImportOptions opt;
    if (const std::string* n = a.get("--name"))
        opt.name = *n;
    if (const std::string* c = a.get("--on-conflict")) {
        if (*c == "rename")
            opt.on_conflict = NamePolicy::rename;
        else if (*c == "skip")
            opt.on_conflict = NamePolicy::skip;
        else
            return usage("--on-conflict must be rename or skip");
    }
    std::string text;
    if (OpResult r = ciayn::presets::read_input(a.pos[0], max_import_bytes, text); !r.ok)
        return fail(r);
    ImportPlan plan = plan_import(store, text, opt);
    if (!plan.code.empty())
        return fail(plan.code, plan.error);
    if (plan.status == ImportStatus::corrupted)
        return fail("corrupted", "not a valid preset file: " + plan.error);
    if (plan.status == ImportStatus::incompatible) {
        fail("incompatible", "this preset cannot be used by this version: " + plan.error);
        return 2;
    }
    json::Value o = import_plan_json(plan);
    std::string head = "'" + plan.candidate.name + "': " + to_string(plan.status);
    for (const auto& w : plan.warnings)
        head += "\nwarning: " + w;
    if (flag(a, "--dry-run")) {
        o.set("dry_run", true);
        return print_ok(std::move(o), head + "\nwould " + (plan.action == "create" ? "import as '" + plan.final_name + "'"
                                                                         : plan.action == "none" ? "do nothing (already present)"
                                                                         : plan.action == "skip" ? "skip (name in use)"
                                                                                                 : "refuse: " + plan.error)
                                          + "\n");
    }
    if (plan.action == "skip") {
        o.set("imported", false);
        return print_ok(std::move(o), head + "\nskipped: a preset named '" + plan.candidate.name + "' exists\n");
    }
    if (plan.action == "refuse")
        return fail("exists", plan.error);
    Preset out;
    const std::string fp = plan.fingerprint;
    if (OpResult r = store.import_preset(text, opt, fp, plan, out); !r.ok)
        return fail(r);
    o = import_plan_json(plan);
    o.set("imported", plan.action == "create");
    if (plan.action == "none")
        return print_ok(std::move(o), head + "\nalready present: nothing changed\n");
    return print_ok(std::move(o), head + "\nimported as '" + out.name + "' [" + out.id + "]\n");
}

int cmd_backup(const PresetStore& store, const Args& a)
{
    const std::string* out = a.get("--output");
    if (!a.pos.empty() || out == nullptr)
        return usage("backup needs --output FILE");
    if (!store.is_open())
        return fail("not_found", "no preset directory: nothing to back up");
    std::string text;
    Backup info;
    if (OpResult r = make_backup(store, text, &info); !r.ok)
        return fail(r);
    if (OpResult r = write_output(*out, text, flag(a, "--force")); !r.ok)
        return fail(r.code, r.message + (r.code == "exists" ? " (use --force to replace it)" : ""));
    std::size_t unloadable = 0;
    for (const auto& e : info.entries)
        unloadable += e.status == Status::invalid || e.status == Status::incompatible;
    json::Value o = json::Value::object();
    o.set("file", *out);
    o.set("entries", static_cast<std::uint64_t>(info.entries.size()));
    o.set("unloadable", static_cast<std::uint64_t>(unloadable));
    json::Value ex = json::Value::array();
    std::string text_ex;
    for (const auto& x : info.excluded) {
        json::Value e = json::Value::object();
        e.set("file", x.id + ".json");
        e.set("reason", x.reason);
        ex.push(std::move(e));
        text_ex += "excluded (unsafe, not backed up): " + x.id + ".json: " + x.reason + "\n";
    }
    o.set("excluded", std::move(ex));
    o.set("startup", info.startup);
    o.set("bytes", static_cast<std::uint64_t>(text.size()));
    return print_ok(std::move(o), "backed up " + std::to_string(info.entries.size()) + " preset files ("
                                      + std::to_string(unloadable) + " invalid / incompatible, kept as they are) to "
                                      + *out + "\n" + text_ex);
}

std::optional<RestoreOptions> restore_options(const Args& a, std::string& why)
{
    RestoreOptions o;
    if (const std::string* m = a.get("--mode")) {
        if (*m == "merge")
            o.mode = RestoreMode::merge;
        else if (*m == "replace")
            o.mode = RestoreMode::replace;
        else {
            why = "--mode must be merge or replace";
            return std::nullopt;
        }
    }
    if (const std::string* c = a.get("--on-conflict")) {
        if (*c == "keep-local")
            o.on_conflict = ConflictPolicy::keep_local;
        else if (*c == "keep-both")
            o.on_conflict = ConflictPolicy::keep_both;
        else if (*c == "use-backup")
            o.on_conflict = ConflictPolicy::use_backup;
        else {
            why = "--on-conflict must be keep-local, keep-both or use-backup";
            return std::nullopt;
        }
    }
    if (const std::string* s = a.get("--startup")) {
        if (*s == "keep")
            o.startup = StartupPolicy::keep;
        else if (*s == "backup")
            o.startup = StartupPolicy::backup;
        else {
            why = "--startup must be keep or backup";
            return std::nullopt;
        }
    }
    return o;
}

json::Value plan_json(const RestorePlan& p, std::string& text)
{
    json::Value o = json::Value::object();
    o.set("mode", p.options.mode == RestoreMode::replace ? "replace" : "merge");
    json::Value items = json::Value::array();
    json::Value omitted = json::Value::array();
    for (const RestoreItem& i : p.items) {
        json::Value v = json::Value::object();
        v.set("id", i.id);
        v.set("name", i.name);
        v.set("status", i.status);
        v.set("action", i.action);
        if (!i.reason.empty())
            v.set("reason", i.reason);
        if (i.final_id != i.id && !i.final_id.empty())
            v.set("final_id", i.final_id);
        if (i.final_name != i.name && !i.final_name.empty())
            v.set("final_name", i.final_name);
        if (i.action == "omitted")
            omitted.push(v);
        items.push(std::move(v));
        text += "  " + i.action + "  " + (i.name.empty() ? i.id : "'" + i.name + "' [" + i.id + "]")
                + (i.status != "ok" ? " (" + i.status + ")" : "") + (i.reason.empty() ? "" : ": " + i.reason)
                + (i.final_name != i.name && !i.final_name.empty() ? " -> '" + i.final_name + "'" : "") + "\n";
    }
    o.set("items", std::move(items));
    o.set("omitted", std::move(omitted));
    o.set("not_managed", strings(p.not_managed));
    o.set("startup_before", p.startup_before);
    o.set("startup_after", p.startup_after);
    o.set("warnings", strings(p.warnings));
    o.set("needs_snapshot", p.needs_snapshot);
    o.set("exact", p.exact);
    for (const auto& n : p.not_managed)
        text += "  not managed (unsafe local file, left as is): " + n + "\n";
    text += "startup: " + p.startup_before + " -> " + p.startup_after + "\n";
    for (const auto& w : p.warnings)
        text += "warning: " + w + "\n";
    return o;
}

int load_backup(const std::string& path, VerifyResult& v)
{
    std::string text;
    if (OpResult r = ciayn::presets::read_input(path, max_backup_bytes, text); !r.ok)
        return fail(r.code == "invalid_value" ? "integrity" : r.code, r.message);
    v = verify_backup(text);
    if (!v.ok)
        return fail("integrity", "the backup is refused: " + v.error);
    return 0;
}

int cmd_verify_backup(const PresetStore& store, const Args& a)
{
    if (a.pos.size() != 1)
        return usage("verify-backup needs one FILE");
    std::string why;
    const auto opt = restore_options(a, why);
    if (!opt)
        return usage(why);
    VerifyResult v;
    if (int rc = load_backup(a.pos[0], v); rc != 0)
        return rc;
    json::Value o = json::Value::object();
    o.set("verified", true);
    o.set("entries", static_cast<std::uint64_t>(v.backup.entries.size()));
    o.set("excluded", static_cast<std::uint64_t>(v.backup.excluded.size()));
    o.set("startup", v.backup.startup);
    o.set("created_at", v.backup.created_at);
    o.set("created_by", v.backup.created_by);
    o.set("warnings", strings(v.warnings));
    std::string text = "backup verified: all " + std::to_string(v.backup.entries.size())
                       + " checksums and the manifest match\n";
    for (const auto& w : v.warnings)
        text += "warning: " + w + "\n";
    if (store.is_open()) {
        RestorePlan plan;
        if (OpResult r = plan_restore(store, v.backup, *opt, plan); !r.ok)
            return fail(r);
        std::string pt;
        o.set("preview", plan_json(plan, pt));
        text += "restore preview:\n" + pt;
    }
    return print_ok(std::move(o), text);
}

int cmd_restore(PresetStore& store, const Args& a)
{
    if (a.pos.size() != 1)
        return usage("restore needs one FILE");
    std::string why;
    const auto opt = restore_options(a, why);
    if (!opt)
        return usage(why);
    VerifyResult v;
    if (int rc = load_backup(a.pos[0], v); rc != 0)
        return rc;
    RestorePlan plan;
    if (OpResult r = plan_restore(store, v.backup, *opt, plan); !r.ok)
        return fail(r);
    std::string text;
    json::Value o = plan_json(plan, text);
    if (flag(a, "--dry-run")) {
        o.set("dry_run", true);
        return print_ok(std::move(o), "restore preview (nothing changed):\n" + text);
    }
    if ((opt->mode == RestoreMode::replace || plan.needs_snapshot) && !flag(a, "--yes"))
        return fail("confirmation_required",
                    std::string(opt->mode == RestoreMode::replace ? "replace removes presets that are not in the backup"
                                                                   : "use-backup overwrites existing presets")
                        + " (" + std::to_string(plan.count("remove")) + " removed, " + std::to_string(plan.count("replace"))
                        + " overwritten; a safety copy is saved first): add --yes");
    const RestoreResult r = store.restore(v.backup, *opt, plan.fingerprint,
                                          [](Stage, std::size_t, std::size_t) { return !g_interrupted.load(); }, &plan);
    if (!r.ok)
        return fail(r.code, r.message);
    text.clear();
    o = plan_json(plan, text);
    o.set("exact", r.exact);
    o.set("snapshot", r.snapshot);
    o.set("written", static_cast<std::uint64_t>(r.written));
    o.set("removed", static_cast<std::uint64_t>(r.removed));
    o.set("startup", r.startup_after);
    o.set("recovered_earlier", r.recovered_earlier);
    const std::size_t omitted = plan.omitted().size();
    std::string head = r.exact ? "restored exactly\n"
                               : "restored with omissions (" + std::to_string(omitted) + " omitted, "
                                     + std::to_string(plan.not_managed.size()) + " local files not managed)\n";
    if (!r.exact && omitted == 0 && plan.not_managed.empty())
        head = "restored (merged into the existing library)\n";
    if (!r.snapshot.empty())
        head += "safety copy of the previous library: " + r.snapshot + "\n";
    return print_ok(std::move(o), head + text);
}

int cmd_recover(PresetStore& store)
{
    std::string what;
    if (OpResult r = store.recover_pending(&what); !r.ok)
        return fail(r);
    json::Value o = json::Value::object();
    o.set("recovered", what.empty() ? json::Value(nullptr) : json::Value(what));
    return print_ok(std::move(o), what.empty() ? "nothing to recover\n"
                                  : what == "rolled_back" ? "an interrupted restore was rolled back: the library is as before it\n"
                                                          : "an interrupted restore was completed\n");
}

void on_signal(int)
{
    g_interrupted.store(true);
}

} // namespace

int main(int argc, char** argv)
{
    std::string dir;
    std::string command;
    Args args;
    static const char* const valued[] = {"--name", "--description", "--values", "--source", "--rate",
                                         "--revision", "--startup-replacement", "--output", "--on-conflict",
                                         "--mode", "--startup"};
    static const char* const flags[] = {"--force", "--dry-run", "--yes"};
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        }
        if (a == "--version") {
            std::printf("ciayn-presets %s\n", CIAYN_VERSION);
            return 0;
        }
        if (a == "--json") {
            g_json = true;
        } else if (a == "--preset-dir") {
            if (i + 1 >= argc || argv[i + 1][0] != '/')
                return usage("--preset-dir needs an absolute directory");
            dir = argv[++i];
        } else if (std::find(std::begin(flags), std::end(flags), a) != std::end(flags)) {
            if (args.get(a) != nullptr)
                return usage(a + " given twice");
            args.opts.emplace_back(a, "");
        } else if (a.rfind("--", 0) == 0) {
            bool known = false;
            for (const char* v : valued)
                known = known || a == v;
            if (!known)
                return usage("unknown option " + a);
            if (i + 1 >= argc)
                return usage(a + " needs a value");
            if (args.get(a) != nullptr)
                return usage(a + " given twice");
            args.opts.emplace_back(a, argv[++i]);
        } else if (command.empty()) {
            command = a;
        } else {
            args.pos.push_back(a);
        }
    }
    if (command.empty())
        return usage("missing command");
    if (command == "validate")
        return cmd_validate(args);

    if (dir.empty())
        dir = PresetStore::default_dir();
    if (dir.empty())
        return fail("io_error", "cannot determine the preset directory (set XDG_CONFIG_HOME or HOME, or use "
                                "--preset-dir)");
    const bool mutating = command == "save" || command == "update" || command == "rename"
        || command == "duplicate" || command == "delete" || command == "import" || command == "recover"
        || (command == "restore" && args.get("--dry-run") == nullptr)
        || (command == "startup" && !args.pos.empty() && args.pos[0] == "set");
    PresetStore store;
    const OpResult o = store.open(dir, mutating || command == "restore");
    if (!o.ok && (mutating || command == "restore" || o.code != "not_found"))
        return fail(o);
    // An interrupted restore is finished (or rolled back) before anything else.
    if (store.is_open() && store.restore_pending() && command != "recover") {
        std::string what;
        if (OpResult r = store.recover_pending(&what); r.ok && !what.empty())
            std::cerr << "ciayn-presets: an interrupted restore was "
                      << (what == "rolled_back" ? "rolled back" : "completed") << '\n';
        else if (!r.ok)
            std::cerr << "ciayn-presets: recovering an interrupted restore failed: " << r.message << '\n';
    }
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    if (command == "list")
        return args.pos.empty() ? cmd_list(store) : usage("list takes no arguments");
    if (command == "show")
        return cmd_show(store, args);
    if (command == "save")
        return cmd_save(store, args);
    if (command == "update")
        return cmd_update(store, args);
    if (command == "rename")
        return cmd_rename(store, args);
    if (command == "duplicate")
        return cmd_duplicate(store, args);
    if (command == "delete")
        return cmd_delete(store, args);
    if (command == "startup")
        return cmd_startup(store, args);
    if (command == "export")
        return cmd_export(store, args);
    if (command == "import")
        return cmd_import(store, args);
    if (command == "backup")
        return cmd_backup(store, args);
    if (command == "verify-backup")
        return cmd_verify_backup(store, args);
    if (command == "restore")
        return cmd_restore(store, args);
    if (command == "recover")
        return cmd_recover(store);
    return usage("unknown command " + command);
}
