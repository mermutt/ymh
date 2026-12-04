#include "ymh/core/tty.hpp"

#include <cerrno>

#include <unistd.h>

namespace ymh {

bool write_bell(int fd) noexcept {
    if (fd < 0 || ::isatty(fd) == 0) {
        return false;
    }
    const char bell = '\a';
    for (;;) {
        const ssize_t written = ::write(fd, &bell, 1);
        if (written == 1) {
            return true;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
}

} // namespace ymh
