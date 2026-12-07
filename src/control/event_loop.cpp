// SPDX-License-Identifier: GPL-3.0-or-later
#include <ciayn/control/event_loop.hpp>

#include <algorithm>
#include <cerrno>
#include <poll.h>

namespace ciayn::control {

EventLoop::Source* PollLoop::add_io(int fd, std::uint32_t mask, IoCallback cb)
{
    auto s = std::make_unique<Source>();
    s->fd = fd;
    s->mask = mask;
    s->cb = std::move(cb);
    sources_.push_back(std::move(s));
    return sources_.back().get();
}

void PollLoop::update_io(Source* source, std::uint32_t mask)
{
    if (source != nullptr)
        source->mask = mask;
}

void PollLoop::remove_io(Source* source)
{
    if (source != nullptr) {
        source->removed = true;   // freed after dispatch (callbacks may remove themselves)
        dirty_ = true;
    }
}

bool PollLoop::run_once(int timeout_ms)
{
    if (dirty_) {
        std::erase_if(sources_, [](const auto& s) { return s->removed; });
        dirty_ = false;
    }
    std::vector<pollfd> fds;
    std::vector<Source*> refs;
    fds.reserve(sources_.size());
    for (const auto& s : sources_) {
        short ev = 0;
        if ((s->mask & io_in) != 0)
            ev |= POLLIN;
        if ((s->mask & io_out) != 0)
            ev |= POLLOUT;
        fds.push_back(pollfd{s->fd, ev, 0});
        refs.push_back(s.get());
    }
    const int rc = ::poll(fds.data(), fds.size(), timeout_ms);
    if (rc < 0)
        return errno == EINTR;
    for (std::size_t i = 0; i < fds.size(); ++i) {
        if (fds[i].revents == 0 || refs[i]->removed)
            continue;
        std::uint32_t ev = 0;
        if ((fds[i].revents & POLLIN) != 0)
            ev |= io_in;
        if ((fds[i].revents & POLLOUT) != 0)
            ev |= io_out;
        if ((fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            ev |= io_err;
        refs[i]->cb(ev);
    }
    return true;
}

} // namespace ciayn::control
