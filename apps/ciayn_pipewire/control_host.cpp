// SPDX-License-Identifier: GPL-3.0-or-later
#include "control_host.hpp"

#include <ciayn/presets/probe.hpp>

#include <fcntl.h>
#include <memory>

#include <cstdio>
#include <ctime>

namespace ciayn::app {

int open_control_endpoint(const ControlOption& option, control::ControlEndpoint& endpoint, std::string& path)
{
    using control::EndpointError;
    if (option.kind == ControlOption::Kind::none) {
        std::printf("[CiAYN] Runtime control disabled (--control-socket none).\n");
        return 0;
    }
    const bool manual = option.kind == ControlOption::Kind::manual;
    path = manual ? option.path : control::default_socket_path();
    if (path.empty()) {
        std::printf("[CiAYN] Runtime control disabled: XDG_RUNTIME_DIR is not set "
                    "(use --control-socket PATH).\n");
        return 0;
    }
    std::string message;
    // Only the default $XDG_RUNTIME_DIR/ciayn-audio directory is ever created.
    const EndpointError e = endpoint.open(path, !manual, control::Identity::current(), message);
    if (e == EndpointError::none) {
        std::printf("[CiAYN] Control socket: %s\n", path.c_str());
        return 0;
    }
    if (manual) {
        std::fprintf(stderr, "[CiAYN] Control socket %s: %s\n", path.c_str(), message.c_str());
        return e == EndpointError::in_use ? kControlInUseExitCode : kControlPathExitCode;
    }
    std::fprintf(stderr, "[CiAYN] Runtime control disabled: %s: %s\n", path.c_str(), message.c_str());
    path.clear();
    return 0;
}

// ---------------------------------------------------------------------------

namespace {

std::uint32_t to_spa(std::uint32_t mask) noexcept
{
    std::uint32_t m = SPA_IO_ERR | SPA_IO_HUP;
    if ((mask & control::io_in) != 0U)
        m |= SPA_IO_IN;
    if ((mask & control::io_out) != 0U)
        m |= SPA_IO_OUT;
    return m;
}

} // namespace

PwEventLoop::~PwEventLoop()
{
    for (auto& s : sources_)
        if (s->spa != nullptr)
            pw_loop_destroy_source(loop_, s->spa);
}

void PwEventLoop::on_io(void* data, int /*fd*/, std::uint32_t mask)
{
    auto* s = static_cast<PwSource*>(data);
    if (s->removed)
        return;
    std::uint32_t events = 0;
    if ((mask & SPA_IO_IN) != 0U)
        events |= control::io_in;
    if ((mask & SPA_IO_OUT) != 0U)
        events |= control::io_out;
    if ((mask & (SPA_IO_ERR | SPA_IO_HUP)) != 0U)
        events |= control::io_err;
    if (events != 0U && s->cb)
        s->cb(events);
}

control::EventLoop::Source* PwEventLoop::add_io(int fd, std::uint32_t mask, IoCallback cb)
{
    collect();
    auto s = std::make_unique<PwSource>();
    s->fd = fd;
    s->mask = mask;
    s->cb = std::move(cb);
    s->owner = this;
    s->spa = pw_loop_add_io(loop_, fd, to_spa(mask), false, &PwEventLoop::on_io, s.get());
    if (s->spa == nullptr)
        return nullptr;
    sources_.push_back(std::move(s));
    return sources_.back().get();
}

void PwEventLoop::update_io(Source* source, std::uint32_t mask)
{
    auto* s = static_cast<PwSource*>(source);
    if (s == nullptr || s->removed || s->spa == nullptr || s->mask == mask)
        return;
    s->mask = mask;
    pw_loop_update_io(loop_, s->spa, to_spa(mask));
}

void PwEventLoop::remove_io(Source* source)
{
    auto* s = static_cast<PwSource*>(source);
    if (s == nullptr || s->removed)
        return;
    s->removed = true;
    if (s->spa != nullptr) {
        pw_loop_destroy_source(loop_, s->spa);
        s->spa = nullptr;
    }
    // The object itself is freed by collect(): we may be inside its callback.
}

void PwEventLoop::collect()
{
    std::erase_if(sources_, [](const std::unique_ptr<PwSource>& s) { return s->removed; });
}

// ---------------------------------------------------------------------------

namespace {

control::ControllerOptions controller_options(const char* mode)
{
    control::ControllerOptions o;
    o.mode = mode;
    return o;
}

control::ProtocolOptions protocol_options(const std::string& path)
{
    control::ProtocolOptions o;
    o.socket_path = path;
    return o;
}

} // namespace

ControlHost::ControlHost(pw_loop* loop, backend::StereoBridge& bridge, control::PresetIdentity identity,
                         control::StartupReport startup, control::Fd preset_dir, const std::string& preset_path,
                         const char* mode, control::ControlEndpoint endpoint, std::string path)
    : loop_(loop)
    , controller_(bridge, std::move(identity), controller_options(mode))
    , protocol_(controller_, protocol_options(path))
    , server_(loop_, protocol_)
    , path_(std::move(path))
{
    controller_.set_startup_report(std::move(startup));
    // M18: detect a replaced / changed active preset file, not only a
    // deleted one (also when the directory is created after the start).
    if (auto probe = ciayn::presets::make_store_probe(preset_dir, preset_path))
        controller_.set_preset_probe(std::move(probe));
    controller_.set_preset_dir(std::move(preset_dir));
    protocol_.set_completer([this](control::ClientId c, const std::string& line) { server_.complete(c, line); });
    server_.start(std::move(endpoint), control::Identity::current().euid);
    if (!controller_.eq_live())
        std::fprintf(stderr, "[CiAYN] FIR design worker unavailable: equalizer changes need "
                             "allow_reconfigure.\n");
}

ControlHost::~ControlHost()
{
    shutdown();
}

control::LiveController::TickReport ControlHost::tick()
{
    const control::Clock::time_point now = control::Clock::now();
    const control::LiveController::TickReport r = controller_.tick(now);
    protocol_.tick(now);
    server_.tick(now);
    loop_.collect();
    return r;
}

bool ControlHost::fast() const
{
    return controller_.busy() || protocol_.waiting();
}

void ControlHost::shutdown()
{
    if (stopped_)
        return;
    stopped_ = true;
    controller_.shutdown();     // cancels open tickets, joins the design worker
    protocol_.flush_waiters();  // answers waiting requests ("cancelled")
    server_.stop();             // flush, close clients, unlink the socket, release the lock
    loop_.collect();
    std::printf("[CiAYN] Control socket closed.\n");
}

void set_timer_rate(pw_loop* loop, spa_source* timer, bool fast, bool& current_fast)
{
    if (timer == nullptr || fast == current_fast)
        return;
    timespec interval{};
    interval.tv_nsec = fast ? 5'000'000 : 50'000'000;
    if (pw_loop_update_timer(loop, timer, &interval, &interval, false) >= 0)
        current_fast = fast;
}

} // namespace ciayn::app
