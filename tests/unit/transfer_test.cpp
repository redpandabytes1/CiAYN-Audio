// SPDX-License-Identifier: GPL-3.0-or-later
// Preset import / export (M18 §1–2): round trips, factory exports,
// conflicts, refused inputs, migration, fingerprints, output safety. All
// files live in a private mkdtemp tree.

#include <ciayn/control/param_json.hpp>
#include <ciayn/presets/transfer.hpp>

#include "test_check.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace json = ciayn::control::json;
using ciayn::control::ChainConfig;
using ciayn::presets::ImportOptions;
using ciayn::presets::ImportPlan;
using ciayn::presets::ImportStatus;
using ciayn::presets::NamePolicy;
using ciayn::presets::OpResult;
using ciayn::presets::Preset;
using ciayn::presets::PresetStore;
using ciayn::test::check;

std::string base;
int counter = 0;

std::string fresh_dir()
{
    const std::string d = base + "/lib" + std::to_string(++counter);
    std::filesystem::create_directories(d);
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

struct timespec mtime(const std::string& path)
{
    struct stat st {};
    ::stat(path.c_str(), &st);
    return st.st_mtim;
}

bool same_time(const struct timespec& a, const struct timespec& b)
{
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

std::size_t file_count(const std::string& dir)
{
    std::size_t n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir))
        n += e.path().extension() == ".json";
    return n;
}

ChainConfig extreme()
{
    ChainConfig c = *ciayn::presets::factory_config("demo");
    c.limiter.ceiling_db = -10.0;
    c.surround.width = 0.0;
    c.equalizer.bands.clear();
    for (int i = 0; i < 32; ++i)
        c.equalizer.bands.push_back({30.0 * (i + 1), (i % 2 ? -0.75 : 0.5), 0.05 + 0.01 * i});
    c.equalizer.tap_count = 8191;
    c.reverb.wet = 0.123456789012345;
    return c;
}

PresetStore open_store(const std::string& dir)
{
    PresetStore s;
    static_cast<void>(s.open(dir, false));
    return s;
}

void round_trip()
{
    const std::string a = fresh_dir(), b = fresh_dir(), out = fresh_dir();
    PresetStore sa = open_store(a), sb = open_store(b);
    Preset p;
    check(sa.create("Late night", "quiet listening", extreme(), {}, 48000, p).ok, "create the source preset");
    // An unknown member survives export and import.
    {
        json::Value doc;
        json::ParseError e;
        static_cast<void>(json::parse(slurp(a + "/" + p.id + ".json"), doc, e));
        doc.set("x_future", "kept");
        spit(a + "/" + p.id + ".json", doc.dump());
    }
    const std::string src_path = a + "/" + p.id + ".json";
    const std::string src_bytes = slurp(src_path);
    const auto src_time = mtime(src_path);
    std::string text, name;
    check(ciayn::presets::make_export(sa, p.id, text, &name).ok && name == "Late night", "export a custom preset");
    check(slurp(src_path) == src_bytes && same_time(mtime(src_path), src_time), "export leaves the stored file untouched");
    json::Value doc;
    json::ParseError e;
    check(json::parse(text, doc, e) && doc.find("export") != nullptr
              && doc.find("export")->find("origin")->as_string() == "custom"
              && doc.find("created_with") != nullptr && doc.find("x_future") != nullptr,
          "export: preset document plus an 'export' member; created_with and unknown members kept");
    // No local information.
    for (const char* var : {"HOME", "USER", "LOGNAME"})
        if (const char* v = std::getenv(var); v != nullptr && std::string(v).size() > 2)
            check(text.find(v) == std::string::npos, (std::string("export contains no $") + var).c_str());
    char host[256] = {};
    ::gethostname(host, sizeof host - 1);
    if (std::string(host).size() > 2)
        check(text.find(host) == std::string::npos, "export contains no host name");
    check(text.find(a) == std::string::npos, "export contains no preset directory path");

    check(ciayn::presets::write_output(out + "/late.ciayn-preset.json", text, false).ok, "write the export");
    struct stat st {};
    ::stat((out + "/late.ciayn-preset.json").c_str(), &st);
    check((st.st_mode & 0777) == 0600, "export file mode 0600");
    std::string in;
    check(ciayn::presets::read_input(out + "/late.ciayn-preset.json", ciayn::presets::max_import_bytes, in).ok
              && in == text,
          "read the export back");

    const ImportPlan plan = ciayn::presets::plan_import(sb, in, {});
    check(plan.status == ImportStatus::ready && plan.final_id == p.id && plan.final_name == "Late night"
              && plan.origin == "custom" && plan.importable() && !plan.summary.empty(),
          "preview: ready, same id and name");
    ImportPlan done;
    Preset got;
    const OpResult r = sb.import_preset(in, {}, plan.fingerprint, done, got);
    check(r.ok && got.id == p.id && ciayn::control::same_config(got.config, p.config) && got.revision == 1
              && got.created == p.created && got.description == "quiet listening",
          "import: bit-exact parameters (32 bands, extremes), same id, revision 1, created kept");
    json::Value stored;
    static_cast<void>(json::parse(slurp(b + "/" + p.id + ".json"), stored, e));
    const json::Value* imp = stored.find("imported");
    check(stored.find("export") == nullptr && imp != nullptr && imp->find("original_id")->as_string() == p.id
              && imp->find("export")->is_object() && stored.find("x_future") != nullptr,
          "stored import: 'export' moved into 'imported' provenance; unknown members kept");

    // Importing again: already present, nothing written.
    const auto before = mtime(b + "/" + p.id + ".json");
    const ImportPlan again = ciayn::presets::plan_import(sb, in, {});
    check(again.status == ImportStatus::already_present && again.action == "none", "re-import: already present");
    check(sb.import_preset(in, {}, again.fingerprint, done, got).ok && file_count(b) == 1
              && same_time(mtime(b + "/" + p.id + ".json"), before),
          "re-import writes nothing");

    // Export of the import, re-imported elsewhere: still the same parameters.
    std::string text2;
    check(ciayn::presets::make_export(sb, p.id, text2).ok, "export an imported preset");
    PresetStore sc = open_store(fresh_dir());
    check(sc.import_preset(text2, {}, {}, done, got).ok && ciayn::control::same_config(got.config, p.config),
          "second-generation round trip bit-exact");
}

void factory_export()
{
    const std::string d = fresh_dir();
    PresetStore s = open_store(d);
    for (const char* f : {"neutral", "demo"}) {
        std::string text, name;
        check(ciayn::presets::make_export(s, f, text, &name).ok, (std::string("export factory ") + f).c_str());
        ImportPlan plan = ciayn::presets::plan_import(s, text, {});
        Preset got;
        const bool ok = s.import_preset(text, {}, plan.fingerprint, plan, got).ok;
        check(ok && plan.origin == "factory" && got.name == name && got.source.kind == "factory"
                  && got.source.preset == f
                  && ciayn::control::same_config(got.config, *ciayn::presets::factory_config(f)),
              (std::string("factory '") + f + "' imports as an ordinary custom preset with factory origin").c_str());
    }
    check(ciayn::presets::factory_config("demo").has_value() && ciayn::presets::is_factory("demo"),
          "factory presets unchanged");
}

std::string preset_text(const std::string& name, const ChainConfig& c, const std::string& id = {})
{
    Preset p;
    p.id = id.empty() ? ciayn::presets::new_id() : id;
    p.name = name;
    p.created = p.modified = ciayn::presets::now_utc();
    p.revision = 4;
    p.config = c;
    return ciayn::presets::serialize(p);
}

void conflicts()
{
    const std::string d = fresh_dir();
    PresetStore s = open_store(d);
    Preset local;
    static_cast<void>(s.create("Bass", "", extreme(), {}, 0, local));

    // Same id, different content: a new id.
    ChainConfig other = extreme();
    other.limiter.ceiling_db = -3.0;
    std::string t = preset_text("Other", other, local.id);
    ImportPlan plan = ciayn::presets::plan_import(s, t, {});
    check(plan.status == ImportStatus::conflict && plan.id_conflict && plan.final_id != local.id
              && plan.final_name == "Other" && plan.importable(),
          "same id, different content: imported under a new id");
    Preset got;
    const OpResult ir = s.import_preset(t, {}, plan.fingerprint, plan, got);
    Preset again;
    const OpResult rr = s.read(local.id, again);
    if (!ir.ok || !rr.ok)
        std::fprintf(stderr, "import: %s / read: %s\n", ir.message.c_str(), rr.message.c_str());
    check(ir.ok && got.id != local.id && rr.ok && again.config.limiter.ceiling_db == -10.0
              && got.config.limiter.ceiling_db == -3.0,
          "the local preset is never overwritten");

    // Name taken: rename / skip / explicit.
    t = preset_text("bass", other);
    plan = ciayn::presets::plan_import(s, t, {});
    check(plan.name_conflict && plan.final_name == "bass (imported)", "name clash (case-insensitive): 'Name (imported)'");
    check(s.import_preset(t, {}, plan.fingerprint, plan, got).ok && got.name == "bass (imported)", "renamed import");
    t = preset_text("Bass", other);
    plan = ciayn::presets::plan_import(s, t, {});
    check(plan.final_name == "Bass (imported 2)", "second clash: 'Name (imported 2)'");
    ImportOptions skip;
    skip.on_conflict = NamePolicy::skip;
    plan = ciayn::presets::plan_import(s, t, skip);
    const std::size_t n = file_count(d);
    check(plan.action == "skip" && !s.import_preset(t, skip, {}, plan, got).ok && file_count(d) == n,
          "on-conflict skip: nothing written");
    ImportOptions named;
    named.name = "Club";
    plan = ciayn::presets::plan_import(s, t, named);
    check(plan.final_name == "Club" && s.import_preset(t, named, plan.fingerprint, plan, got).ok && got.name == "Club",
          "explicit name");
    named.name = "club";
    plan = ciayn::presets::plan_import(s, t, named);
    check(!plan.importable() && plan.name_conflict, "explicit name already taken: refused");
    named.name = "Neutral";
    check(!ciayn::presets::plan_import(s, t, named).importable(), "explicit reserved name: refused");

    // 64-code-point limit with the suffix.
    const std::string long_name = std::string(60, 'x') + "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9";   // 64 code points
    static_cast<void>(s.create(long_name, "", other, {}, 0, got));
    plan = ciayn::presets::plan_import(s, preset_text(long_name, extreme()), {});
    check(plan.importable() && ciayn::presets::validate_name(plan.final_name).empty()
              && plan.final_name.find(" (imported)") != std::string::npos,
          "renaming respects the 64 code point limit (UTF-8 safe)");

    // Fingerprint: the library changes between preview and commit.
    t = preset_text("Fresh", other);
    plan = ciayn::presets::plan_import(s, t, {});
    static_cast<void>(s.create("Meanwhile", "", other, {}, 0, got));
    const std::size_t before = file_count(d);
    const OpResult r = s.import_preset(t, {}, plan.fingerprint, plan, got);
    check(!r.ok && r.code == "conflict" && file_count(d) == before, "library changed since the preview: conflict, nothing written");
}

void refused_inputs()
{
    const std::string d = fresh_dir();
    PresetStore s = open_store(d);
    const std::string good = preset_text("Good", extreme());
    // Truncations.
    int refused = 0, total = 0;
    for (std::size_t cut = 0; cut + 1 < good.size(); cut += 64) {
        ++total;
        const ImportPlan p = ciayn::presets::plan_import(s, good.substr(0, cut), {});
        refused += p.status == ImportStatus::corrupted && !p.importable();
    }
    check(refused == total, ("truncated at every 64th byte: corrupted (" + std::to_string(total) + " cuts)").c_str());
    const auto status = [&](const std::string& t) { return ciayn::presets::plan_import(s, t, {}).status; };
    check(status("{\"format\": \"ciayn-preset\", \"name\": \"\xff\"}") == ImportStatus::corrupted, "invalid UTF-8: corrupted");
    std::string dup = good;
    dup.insert(1, "\"name\":\"A\",");
    check(status(dup) == ImportStatus::corrupted, "duplicate keys: corrupted");
    std::string nan = good;
    const std::size_t pos = nan.find("\"limiter.ceiling_db\":");
    nan.replace(pos, nan.find_first_of(",}", pos) - pos, "\"limiter.ceiling_db\":NaN");
    check(status(nan) == ImportStatus::corrupted, "NaN: corrupted");
    json::Value doc;
    json::ParseError e;
    static_cast<void>(json::parse(good, doc, e));
    json::Value future = doc;
    future.set("schema_version", ciayn::presets::schema_version + 1);
    check(status(future.dump()) == ImportStatus::incompatible, "newer schema (v1.1: 3): incompatible");
    json::Value unknown = doc;
    json::Value params = *doc.find("parameters");
    params.set("bass.boost_db", 3.0);
    unknown.set("parameters", params);
    check(status(unknown.dump()) == ImportStatus::incompatible, "unknown parameter: incompatible");
    check(file_count(d) == 0, "refused inputs: nothing written");

    // Migration with a synthetic added-in table.
    static const ciayn::presets::AddedParameter added[] = {{"limiter.release_ms", 2}};
    json::Value old = doc;
    json::Value np = json::Value::object();
    for (const auto& [k, v] : doc.find("parameters")->members())
        if (k != "limiter.release_ms")
            np.set(k, v);
    old.set("parameters", np);
    old.set("schema_version", 1);   // a schema-1 (v1.0) file
    ImportOptions mig;
    mig.added = added;
    ImportPlan plan = ciayn::presets::plan_import(s, old.dump(), mig);
    Preset got;
    check(plan.status == ImportStatus::needs_migration && plan.migration, "older schema: needs migration");
    check(s.import_preset(old.dump(), mig, plan.fingerprint, plan, got).ok
              && got.config.limiter.release_ms
                  == ciayn::control::default_value(ciayn::control::ParamId::limiter_release).number,
          "migrated import: missing parameter filled with its default, stored in the current schema");

    // Rate warnings.
    ChainConfig damp = extreme();
    damp.reverb.damping_frequency_hz = 20000.0;
    plan = ciayn::presets::plan_import(s, preset_text("Damp", damp), {});
    bool warned = false;
    for (const auto& w : plan.warnings)
        warned = warned || w.find("44100") != std::string::npos;
    check(plan.importable() && warned, "damping 20 kHz: importable, warned at 44.1 kHz");

    // A newer exporter is warned about.
    std::string newer_text;
    static_cast<void>(ciayn::presets::make_export(s, "demo", newer_text));
    json::Value nd;
    static_cast<void>(json::parse(newer_text, nd, e));
    json::Value ex = *nd.find("export");
    json::Value by = json::Value::object();
    by.set("app", "ciayn-audio");
    by.set("version", "99.0.0");
    ex.set("exported_by", by);
    nd.set("export", ex);
    plan = ciayn::presets::plan_import(s, nd.dump(), {});
    warned = false;
    for (const auto& w : plan.warnings)
        warned = warned || w.find("newer CiAYN") != std::string::npos;
    check(plan.importable() && warned, "made by a newer CiAYN: warned");

    // Hostile input files.
    const std::string in = fresh_dir();
    spit(in + "/ok.json", good);
    std::string text;
    check(::symlink((in + "/ok.json").c_str(), (in + "/link.json").c_str()) == 0
              && !ciayn::presets::read_input(in + "/link.json", ciayn::presets::max_import_bytes, text).ok,
          "symlinked input refused");
    check(::mkfifo((in + "/fifo").c_str(), 0600) == 0
              && !ciayn::presets::read_input(in + "/fifo", ciayn::presets::max_import_bytes, text).ok,
          "FIFO refused (without blocking)");
    check(!ciayn::presets::read_input(in, ciayn::presets::max_import_bytes, text).ok, "directory refused");
    spit(in + "/big.json", std::string(ciayn::presets::max_import_bytes + 1, ' '));
    check(!ciayn::presets::read_input(in + "/big.json", ciayn::presets::max_import_bytes, text).ok, "oversize refused");
    check(ciayn::presets::read_input(in + "/missing.json", 100, text).code == "not_found", "missing input: not_found");
}

void output_safety()
{
    const std::string d = fresh_dir();
    spit(d + "/exists.json", "old");
    const OpResult r = ciayn::presets::write_output(d + "/exists.json", "new", false);
    check(!r.ok && r.code == "exists" && slurp(d + "/exists.json") == "old", "existing destination: refused, unchanged");
    check(ciayn::presets::write_output(d + "/exists.json", "new", true).ok && slurp(d + "/exists.json") == "new",
          "explicit overwrite");
    spit(d + "/target", "target");
    static_cast<void>(::symlink((d + "/target").c_str(), (d + "/link.json").c_str()));
    check(ciayn::presets::write_output(d + "/link.json", "x", false).code == "exists", "symlinked destination: exists");
    check(ciayn::presets::write_output(d + "/link.json", "x", true).ok && slurp(d + "/target") == "target"
              && std::filesystem::is_regular_file(std::filesystem::symlink_status(d + "/link.json")),
          "overwrite replaces the symlink itself, never its target");
    for (int step = 1; step <= 3; ++step) {
        ciayn::control::WriteFault f{step, false};
        const OpResult w = ciayn::presets::write_output(d + "/fault.json", "data", false, &f);
        bool partial = false;
        for (const auto& e : std::filesystem::directory_iterator(d))
            partial = partial || e.path().filename().string().find(".tmp-") != std::string::npos;
        check(!w.ok && !partial && (step == 3 ? slurp(d + "/fault.json") == "data" : !std::filesystem::exists(d + "/fault.json")),
              ("injected write fault at step " + std::to_string(step) + ": no partial file").c_str());
        std::filesystem::remove(d + "/fault.json");
    }
    check(ciayn::presets::compare_versions("0.10.0", "0.9.9") == 1 && ciayn::presets::compare_versions("1.0", "1.0.0") == 0
              && ciayn::presets::compare_versions("0.1.0", "99.0.0") == -1,
          "version comparison");
}

} // namespace

int main()
{
    char tmpl[] = "/tmp/ciayn-transfer-test-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr)
        return 2;
    base = tmpl;
    round_trip();
    factory_export();
    conflicts();
    refused_inputs();
    output_safety();
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    return ciayn::test::finish("preset transfer");
}
