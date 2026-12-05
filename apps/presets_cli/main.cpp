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
//
// --values is a complete parameter set: an object with every parameter id
// of get_parameters (as `show --json` prints under "parameters").
//
// Exit status: 0 success, 1 operation failed (conflict, I/O, not found,
// ...), 2 usage or validation error. With --json, stdout carries one JSON
// object: {"ok":true,...} or {"ok":false,"error":{"code","message"}}.
//
// Qt-free; never talks to the engine (tools/ciayn-ctl does that).

#include <ciayn/control/json.hpp>
#include <ciayn/control/param_json.hpp>
#include <ciayn/control/parameters.hpp>
#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_store.hpp>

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
        "\n"
        "Default DIR: $XDG_CONFIG_HOME/CiAYN/presets (~/.config/CiAYN/presets).\n"
        "Exit status: 0 ok, 1 operation failed, 2 usage / validation error.\n";
    return 2;
}

int exit_code(const std::string& code)
{
    return code == "invalid_value" || code == "bad_request" || code == "unknown_parameter" || code == "out_of_range"
            || code == "usage"
        ? 2
        : 1;
}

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
    if (store.is_open()) {
        for (const Entry& e : store.list()) {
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

} // namespace

int main(int argc, char** argv)
{
    std::string dir;
    std::string command;
    Args args;
    static const char* const valued[] = {"--name", "--description", "--values", "--source", "--rate",
                                         "--revision", "--startup-replacement"};
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        }
        if (a == "--json") {
            g_json = true;
        } else if (a == "--preset-dir") {
            if (i + 1 >= argc || argv[i + 1][0] != '/')
                return usage("--preset-dir needs an absolute directory");
            dir = argv[++i];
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
        || command == "duplicate" || command == "delete" || (command == "startup" && !args.pos.empty()
                                                             && args.pos[0] == "set");
    PresetStore store;
    const OpResult o = store.open(dir, mutating);
    if (!o.ok && (mutating || o.code != "not_found"))
        return fail(o);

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
    return usage("unknown command " + command);
}
