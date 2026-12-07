// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/presets/probe.hpp>

#include <ciayn/control/safe_file.hpp>
#include <ciayn/presets/preset_file.hpp>
#include <ciayn/presets/preset_store.hpp>

#include <cerrno>
#include <fcntl.h>

namespace ciayn::presets {

namespace {

bool same_stat(const struct stat& a, const struct stat& b) noexcept
{
    return a.st_ino == b.st_ino && a.st_dev == b.st_dev && a.st_size == b.st_size
           && a.st_mtim.tv_sec == b.st_mtim.tv_sec && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
           && a.st_ctim.tv_sec == b.st_ctim.tv_sec && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}

} // namespace

StoreProbe::StoreProbe(control::Fd dir, const control::Identity& id) : dir_(std::move(dir)), identity_(id) {}

StoreProbe::StoreProbe(std::string path, const control::Identity& id) : path_(std::move(path)), identity_(id) {}

std::unique_ptr<control::ActivePresetProbe> make_store_probe(const control::Fd& dir, const std::string& path)
{
    if (dir.valid()) {
        const int dup = ::fcntl(dir.get(), F_DUPFD_CLOEXEC, 0);
        if (dup >= 0)
            return std::make_unique<StoreProbe>(control::Fd(dup));
    }
    if (!path.empty())
        return std::make_unique<StoreProbe>(path);
    return nullptr;
}

control::ActivePresetProbe::Result StoreProbe::check(const std::string& id)
{
    Result r;
    if (!valid_id(id))
        return r;   // unknown
    if (!dir_.valid()) {
        if (path_.empty())
            return r;
        // Opened once it exists. Until then no verdict, as in M17 (an
        // engine without a preset directory never judged the active preset).
        PresetStore store;
        if (!store.open(path_, false, identity_).ok)
            return r;   // unknown
        const int dup = ::fcntl(store.dir_fd(), F_DUPFD_CLOEXEC, 0);
        if (dup < 0)
            return r;
        dir_ = control::Fd(dup);
    }
    if (id != cached_id_) {
        cached_id_ = id;
        have_cache_ = false;
    }
    // 1. Never wait: a writer holding the library means "later".
    control::DirLock lock;
    std::string error;
    control::DirLock::Failure why = control::DirLock::Failure::none;
    if (!lock.lock(dir_.get(), ".lock", control::DirLock::Kind::shared, std::chrono::milliseconds(0), error, &why)
        && why != control::DirLock::Failure::no_lock_file) {
        r.verdict = why == control::DirLock::Failure::timeout ? Verdict::busy : Verdict::unknown;
        return r;
    }
    // 2. An interrupted restore: the files are not the library's state.
    struct stat st {};
    if (::fstatat(dir_.get(), ".restore-journal", &st, AT_SYMLINK_NOFOLLOW) == 0)
        return r;   // unknown
    // 3. The file itself.
    const std::string name = id + ".json";
    if (::fstatat(dir_.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        r.verdict = errno == ENOENT ? Verdict::missing : Verdict::unknown;
        return r;
    }
    if (have_cache_ && same_stat(st, cached_)) {
        r.verdict = Verdict::unchanged;
        return r;
    }
    cached_ = st;
    have_cache_ = true;
    std::string text;
    ++reads_;
    if (control::read_regular(dir_.get(), name, max_file_bytes, identity_, text, error) != control::ReadResult::ok) {
        r.verdict = Verdict::invalid;
        return r;
    }
    Preset p;
    const ParseResult pr = parse_preset(text, id, p);
    if (pr.status != Status::ok && pr.status != Status::upgraded) {
        r.verdict = Verdict::invalid;
        return r;
    }
    r.verdict = Verdict::changed;
    r.name = p.name;
    r.revision = p.revision;
    r.config = p.config;
    return r;
}

} // namespace ciayn::presets
