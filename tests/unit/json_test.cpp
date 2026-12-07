// SPDX-License-Identifier: GPL-3.0-or-later
// JSON parser/writer: valid and invalid corpora, limits, UTF-8, round trips
// and a deterministic mutation fuzz (run under ASan/UBSan too).

#include <ciayn/control/json.hpp>

#include "test_check.hpp"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace {

namespace json = ciayn::control::json;
using ciayn::test::check;

bool ok(const std::string& text, json::Value* out = nullptr)
{
    json::Value v;
    json::ParseError e;
    const bool r = json::parse(text, v, e);
    if (out != nullptr)
        *out = v;
    return r;
}

void valid_corpus()
{
    const std::vector<std::string> good = {
        "null", "true", "false", "0", "-0", "1.5", "-12e3", "1E-7", "\"\"", "\"a\\nb\"",
        "[]", "{}", "[1,[2,[3]]]", R"({"a":1,"b":[true,null],"c":{"d":"e"}})",
        "  {\"v\" : 1 }  ", R"("\u00e9\ud83d\ude00")", "\"\xc3\xa9\"", "1.7976931348623157e308",
    };
    bool all = true;
    for (const auto& g : good) {
        if (!ok(g)) {
            all = false;
            std::cerr << "  rejected valid: " << g << '\n';
        }
    }
    check(all, "valid corpus parses");

    json::Value v;
    check(ok(R"({"v":1,"cmd":"hello","x":[1,2.5,"s"]})", &v) && v.is_object()
              && v.find("v")->as_number() == 1.0 && v.find("cmd")->as_string() == "hello"
              && v.find("x")->items().size() == 3 && v.find("missing") == nullptr,
          "object members are accessible");
    check(ok(R"("\ud83d\ude00")", &v) && v.as_string() == "\xF0\x9F\x98\x80",
          "surrogate pair decodes to one 4-byte UTF-8 code point");
}

void invalid_corpus()
{
    const std::vector<std::string> bad = {
        "", " ", "nul", "tru", "01", "1.", ".5", "+1", "1e", "--1", "NaN", "Infinity", "-Infinity",
        "1e999", "[1,]", "[,1]", "{\"a\"}", "{\"a\":}", "{a:1}", "{\"a\":1,}", "\"abc", "\"\\x\"",
        "\"\\u12\"", "\"\\ud800\"", "\"\\udc00\"", "\"\\ud800\\u0041\"", "\"a\tb\"", "\"\\u0000\"",
        "[1] x", "{\"a\":1}{", "{\"a\":1,\"a\":2}", "\"\xff\"", "\"\xc0\xaf\"", "\"\xed\xa0\x80\"",
        "\"\xf4\x90\x80\x80\"", "[", "{", "\"\xe2\x82\"",
    };
    bool all = true;
    for (const auto& b : bad) {
        if (ok(b)) {
            all = false;
            std::cerr << "  accepted invalid: " << b << '\n';
        }
    }
    check(all, "invalid corpus (syntax, NaN/Inf, overflow, bad escapes, surrogates, "
               "control chars, duplicate keys, bad UTF-8) is rejected");
}

void limits()
{
    std::string deep16(16, '[');
    deep16 += std::string(16, ']');
    std::string deep17(17, '[');
    deep17 += std::string(17, ']');
    check(ok(deep16), "depth 16 accepted");
    check(!ok(deep17), "depth 17 rejected");

    std::string arr256 = "[";
    for (int i = 0; i < 256; ++i)
        arr256 += (i ? ",0" : "0");
    arr256 += "]";
    std::string arr257 = arr256.substr(0, arr256.size() - 1) + ",0]";
    check(ok(arr256), "256 array elements accepted");
    check(!ok(arr257), "257 array elements rejected");

    std::string obj257 = "{";
    for (int i = 0; i < 257; ++i)
        obj257 += (i ? "," : "") + std::string("\"k") + std::to_string(i) + "\":0";
    obj257 += "}";
    check(!ok(obj257), "257 object members rejected");

    check(!ok("\"" + std::string(9000, 'a') + "\""), "over-long string rejected");
    check(!ok("1" + std::string(80, '0')), "over-long number rejected");

    json::ParseError e;
    json::Value v;
    check(!json::parse("[1, 2, x]", v, e) && e.offset == 7 && !e.message.empty(),
          "error reports message and offset");
}

void writer()
{
    json::Value v = json::Value::object();
    v.set("s", "quote\" back\\ nl\n ctl\x01 \xc3\xa9");
    v.set("n", 0.1);
    v.set("neg0", -0.0);
    v.set("big", 1e300);
    v.set("nan", std::nan(""));
    v.set("i", std::int64_t{-42});
    json::Value a = json::Value::array();
    a.push(true);
    a.push(nullptr);
    v.set("a", a);
    const std::string text = v.dump();
    check(text == R"({"s":"quote\" back\\ nl\n ctl\u0001 )" "\xc3\xa9"
                  R"(","n":0.1,"neg0":0,"big":1e+300,"nan":null,"i":-42,"a":[true,null]})",
          "writer escapes, shortest numbers, NaN as null");

    json::Value back;
    check(ok(text, &back) && back.dump() == text, "writer output round-trips");

    bool exact = true;
    for (double d : {0.1, 1.0 / 3.0, -24.0, 6.02214076e23, 5e-324, 48000.0}) {
        std::string s;
        json::write_number(s, d);
        json::Value r;
        exact = exact && ok(s, &r) && r.as_number() == d;
    }
    check(exact, "numbers round-trip exactly");
}

void fuzz()
{
    const std::vector<std::string> seeds = {
        R"({"v":1,"id":7,"cmd":"set_parameters","changes":[{"id":"limiter.ceiling_db","value":-3}]})",
        R"({"v":1,"id":"x","cmd":"get_status"})",
        R"([{"a":[1,2,{"b":"\u00e9"}]},null,true,-1.5e-3])",
    };
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    auto rnd = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    const char alphabet[] = "{}[],:\"\\0123456789.eE+-tfnul \xc3\xa9\xff\x01";
    std::size_t accepted = 0;
    bool roundtrip = true;
    for (int i = 0; i < 200'000; ++i) {
        std::string s = seeds[rnd() % seeds.size()];
        const int edits = 1 + static_cast<int>(rnd() % 4);
        for (int k = 0; k < edits && !s.empty(); ++k) {
            const std::size_t pos = rnd() % s.size();
            switch (rnd() % 3) {
            case 0: s[pos] = alphabet[rnd() % (sizeof alphabet - 1)]; break;
            case 1: s.erase(pos, 1 + rnd() % 3); break;
            default: s.insert(pos, 1, alphabet[rnd() % (sizeof alphabet - 1)]); break;
            }
        }
        json::Value v;
        json::ParseError e;
        if (json::parse(s, v, e)) {
            ++accepted;
            json::Value r;
            json::ParseError e2;
            roundtrip = roundtrip && json::parse(v.dump(), r, e2) && r.dump() == v.dump();
        }
    }
    std::cout << "  fuzz: 200000 mutated inputs, " << accepted << " valid\n";
    check(roundtrip, "fuzz: 200000 mutated inputs, no crash; every accepted value round-trips");
}

} // namespace

int main()
{
    valid_corpus();
    invalid_corpus();
    limits();
    writer();
    fuzz();
    return ciayn::test::finish("JSON");
}
