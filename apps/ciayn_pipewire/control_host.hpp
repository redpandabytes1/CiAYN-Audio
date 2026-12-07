// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Runtime control (M15) inside ciayn-audio: the control socket on the
// PipeWire main loop (pw_loop_add_io), the LiveController that owns the
// configuration, and the protocol handler. Shared by the manual filter and
// the smart filter mode.
//
// Everything here runs on the main-loop thread (the control thread),
// except the FIR design worker owned by LiveController.

#include <ciayn/backend/stereo_bridge.hpp>
#include <ciayn/control/control_server.hpp>
#include <ciayn/control/event_loop.hpp>
#include <ciayn/control/live_controller.hpp>
#include <ciayn/control/protocol.hpp>
#include <ciayn/control/secure_dir.hpp>

#include <pipewire/pipewire.h>

#include <memory>
#include <string>
#include <vector>

namespace ciayn::app {

// --control-socket PATH | none; absent = the default path.
struct ControlOption {
    enum class Kind { default_path, manual, none } kind{Kind::default_path};
    std::string path;
};

// Exit codes for a manual control socket path (before any node exists).
inline constexpr int kControlPathExitCode = 2;
inline constexpr int kControlInUseExitCode = 3;

// Opens (validates, locks, binds) the control endpoint. Returns 0 to
// continue - `endpoint` is open, or control is disabled (default path
// problems, or "none") - or an exit code for a manual path that failed.
int open_control_endpoint(const ControlOption& option, control::ControlEndpoint& endpoint,
                          std::string& path);

// control::EventLoop over a pw_loop (main loop).
class PwEventLoop final : public control::EventLoop {
public:
    explicit PwEventLoop(pw_loop* loop) : loop_(loop) {}
    ~PwEventLoop() override;

    Source* add_io(int fd, std::uint32_t mask, IoCallback cb) override;
    void update_io(Source* source, std::uint32_t mask) override;
    void remove_io(Source* source) override;

    // Frees removed sources (never inside their own callback).
    void collect();

private:
    struct PwSource : control::EventLoop::Source {
        PwEventLoop* owner{nullptr};
        spa_source* spa{nullptr};
    };
    static void on_io(void* data, int fd, std::uint32_t mask);

    pw_loop* loop_;
    std::vector<std::unique_ptr<PwSource>> sources_;
};

class ControlHost {
public:
    // `identity`: what the chain already holds (M17); `startup`: how it was
    // chosen; `preset_dir` / `preset_path`: for the active-preset self-check
    // (optional; the path is used when the directory did not exist yet).
    ControlHost(pw_loop* loop, backend::StereoBridge& bridge, control::PresetIdentity identity,
                control::StartupReport startup, control::Fd preset_dir, const std::string& preset_path,
                const char* mode, control::ControlEndpoint endpoint, std::string path);
    ~ControlHost();
    ControlHost(const ControlHost&) = delete;
    ControlHost& operator=(const ControlHost&) = delete;

    // One timer step: LiveController::tick() (which runs
    // StereoBridge::service()), answers due requests, idle timeouts.
    control::LiveController::TickReport tick();

    // True while tickets or a reconfiguration need the fast (5 ms) tick.
    [[nodiscard]] bool fast() const;

    // Shutdown, in order: cancel every open ticket and join the design
    // worker, answer waiting requests, close clients / the socket (removed;
    // the lock file stays). Call before StereoBridge::stop().
    void shutdown();

    [[nodiscard]] const std::string& path() const noexcept { return path_; }

private:
    PwEventLoop loop_;
    control::LiveController controller_;
    control::Protocol protocol_;
    control::ControlServer server_;
    std::string path_;
    bool stopped_{false};
};

// Re-arms the service timer at 5 ms (fast) or 50 ms when that changes.
void set_timer_rate(pw_loop* loop, spa_source* timer, bool fast, bool& current_fast);

} // namespace ciayn::app
