#pragma once
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include "state.hpp"
#include "private_store.hpp"

namespace ghn {
class CollectorLease {
public:
    CollectorLease() = default;
    CollectorLease(const CollectorLease&) = delete;
    CollectorLease& operator=(const CollectorLease&) = delete;
    ~CollectorLease() { if (fd_ >= 0) ::close(fd_); }
    void acquire(const std::string& directory, bool create, bool managing_fence = false) {
        State::prepare_directory(directory, create);
        fd_ = ::open((directory + "/native-writer.lock").c_str(), O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_RDWR, 0600);
        if (fd_ < 0 || ::flock(fd_, LOCK_EX | LOCK_NB) < 0)
            throw std::runtime_error("native writer already active or state lock unavailable");
        if (!managing_fence) require_unfenced(directory);
    }
private:
    int fd_ = -1;
};

}  // namespace ghn
