// SPDX-License-Identifier: GPL-3.0-or-later
// SHA-256 and base64 (M18): NIST vectors, sha256sum cross-check, strict
// decoding.

#include <ciayn/presets/digest.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

using namespace ciayn::presets;

namespace {

int failures = 0;

void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what.c_str());
    }
}

std::string system_sha256(const std::string& data)
{
    char tmpl[] = "/tmp/ciayn-digest-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd < 0)
        return {};
    (void)!::write(fd, data.data(), data.size());
    ::close(fd);
    std::string cmd = std::string("sha256sum ") + tmpl;
    FILE* p = ::popen(cmd.c_str(), "r");
    std::string out;
    if (p != nullptr) {
        char buf[128];
        if (std::fgets(buf, sizeof buf, p) != nullptr)
            out.assign(buf, 64);
        ::pclose(p);
    }
    ::unlink(tmpl);
    return out;
}

} // namespace

int main()
{
    // FIPS 180-4 / NIST CAVP examples.
    check(sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "empty");
    check(sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "abc");
    check(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
              == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "448-bit message");
    {
        Sha256 s;
        const std::string chunk(1000, 'a');
        for (int i = 0; i < 1000; ++i)
            s.update(chunk);
        const auto d = s.finish();
        char hex[65];
        for (std::size_t i = 0; i < 32; ++i)
            std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
        check(std::string(hex) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
              "one million 'a' (streamed)");
    }
    // Every length around block boundaries, against sha256sum.
    std::mt19937 rng(18);
    const bool have_tool = !system_sha256("x").empty();
    for (std::size_t n : {1u, 55u, 56u, 63u, 64u, 65u, 119u, 120u, 127u, 128u, 1000u, 65536u}) {
        std::string data(n, '\0');
        for (char& c : data)
            c = static_cast<char>(rng() & 0xff);
        if (have_tool)
            check(sha256_hex(data) == system_sha256(data), "sha256sum agrees, length " + std::to_string(n));
        // Split updates give the same digest.
        Sha256 s;
        for (std::size_t i = 0; i < n; i += 7)
            s.update(data.data() + i, std::min<std::size_t>(7, n - i));
        const auto d = s.finish();
        std::string hex;
        for (auto b : d) {
            char t[3];
            std::snprintf(t, 3, "%02x", b);
            hex += t;
        }
        check(hex == sha256_hex(data), "chunked update, length " + std::to_string(n));
    }
    check(valid_sha256_hex(sha256_hex("x")) && !valid_sha256_hex("ABC") && !valid_sha256_hex(std::string(64, 'g')),
          "valid_sha256_hex");

    // base64: RFC 4648 vectors.
    const std::pair<const char*, const char*> vec[] = {{"", ""},        {"f", "Zg=="},     {"fo", "Zm8="},
                                                       {"foo", "Zm9v"}, {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="},
                                                       {"foobar", "Zm9vYmFy"}};
    for (const auto& [plain, enc] : vec) {
        check(base64_encode(plain) == enc, std::string("encode ") + plain);
        const auto d = base64_decode(enc);
        check(d && *d == plain, std::string("decode ") + enc);
    }
    for (std::size_t n = 0; n <= 300; ++n) {
        std::string data(n, '\0');
        for (char& c : data)
            c = static_cast<char>(rng() & 0xff);
        const auto d = base64_decode(base64_encode(data));
        check(d && *d == data, "round trip, length " + std::to_string(n));
    }
    for (const char* bad : {"Zg=", "Zg", "Z===", "=Zg=", "Zg==Zg==", "Zm9v\n", " Zm9v", "Zm9v YmFy", "Zm-v",
                            "Zm_v", "Zh==", "Zm9=", "Zm=v", "Zm9vYmFy="}) {
        check(!base64_decode(bad).has_value(), std::string("refuses '") + bad + "'");
    }
    if (failures == 0)
        std::printf("All digest tests passed.\n");
    return failures == 0 ? 0 : 1;
}
