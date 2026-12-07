// SPDX-License-Identifier: GPL-3.0-or-later
#include "instance_lock.hpp"

#include <cerrno>
#include <cstdlib>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace ciayn::app {

std::string smart_lock_path()
{
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && runtime[0] == '/')
        return std::string(runtime) + "/ciayn-audio-smart.lock";
    return "/tmp/ciayn-audio-smart-" + std::to_string(getuid()) + ".lock";
}

InstanceLock::Result InstanceLock::acquire()
{
    path_ = smart_lock_path();
    fd_ = open(path_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd_ < 0)
        return Result::error;
    if (flock(fd_, LOCK_EX | LOCK_NB) == 0)
        return Result::acquired;
    const bool busy = errno == EWOULDBLOCK;
    close(fd_);
    fd_ = -1;
    return busy ? Result::held_elsewhere : Result::error;
}

InstanceLock::~InstanceLock()
{
    if (fd_ >= 0)
        close(fd_);   // releases the lock; the file itself is left in place (harmless)
}

} // namespace ciayn::app
