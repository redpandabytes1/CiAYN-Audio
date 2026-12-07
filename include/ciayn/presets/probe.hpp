// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The engine's view of its active custom preset file (M18 §4.7). Never
// waits: a library held by a writer, or an interrupted restore, is "check
// again later". The file is read (under the shared lock) only when its
// inode, size or times changed since it was last verified.

#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/secure_dir.hpp>

#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <sys/stat.h>

namespace ciayn::presets {

class StoreProbe final : public control::ActivePresetProbe {
public:
    explicit StoreProbe(control::Fd dir, const control::Identity& id = control::Identity::current());
    // A directory that may not exist yet (created later by the GUI or the
    // CLI): opened on the first check that finds it; until then no verdict.
    explicit StoreProbe(std::string path, const control::Identity& id = control::Identity::current());
    Result check(const std::string& id) override;
    [[nodiscard]] std::uint64_t file_reads() const noexcept { return reads_; }   // test hook

private:
    control::Fd dir_;
    std::string path_;
    control::Identity identity_;
    std::string cached_id_;
    struct stat cached_ {};
    bool have_cache_{false};
    std::uint64_t reads_{0};
};

// The engine's probe: on a duplicate of the startup directory descriptor
// when the directory existed, else on its path (nullptr if neither).
[[nodiscard]] std::unique_ptr<control::ActivePresetProbe> make_store_probe(const control::Fd& dir,
                                                                           const std::string& path);

} // namespace ciayn::presets
