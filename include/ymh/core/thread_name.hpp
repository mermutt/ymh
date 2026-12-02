#pragma once

// Best-effort Linux thread naming. `pthread_setname_np` caps the name at 15
// bytes; the helper truncates rather than failing. Never throws, safe from any
// thread. Instrumentation only: no behavior depends on it.

#include <pthread.h>

#include <cstddef>
#include <string_view>

namespace ymh {

inline void set_current_thread_name(std::string_view name) noexcept {
#if defined(__linux__)
    char buffer[16] = {};
    const std::size_t length =
        name.size() < sizeof(buffer) - 1 ? name.size() : sizeof(buffer) - 1;
    for (std::size_t index = 0; index < length; ++index) {
        buffer[index] = name[index];
    }
    (void)pthread_setname_np(pthread_self(), buffer);
#else
    (void)name;
#endif
}

} // namespace ymh
