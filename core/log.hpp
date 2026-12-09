// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

// Lean log, always on. Callers log failures and state changes only, never
// per frame, so each line is one formatted write to stderr: the runtime's own
// log keeps exactly the lines it had. MUXLESS_LOG_DIR adds a timestamped copy
// in core-<pid>.log; a missing or unwritable directory only drops the copy.
namespace muxlessLog {

inline int mirror() {
    static const int fd = [] {
        const char *dir = std::getenv("MUXLESS_LOG_DIR");
        if (!dir || !*dir)
            return -1;
        char path[4096];
        if (std::snprintf(path, sizeof(path), "%s/core-%d.log", dir, int(getpid())) >= int(sizeof(path)))
            return -1;
        return open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    }();
    return fd;
}

[[gnu::format(printf, 1, 2)]] inline void line(const char *format, ...) {
    constexpr size_t capacity = 4096;
    char text[capacity];
    va_list arguments;
    va_start(arguments, format);
    const int written = std::vsnprintf(text, capacity, format, arguments);
    va_end(arguments);
    if (written <= 0)
        return;
    auto size = std::min<size_t>(size_t(written), capacity - 1);
    if (text[size - 1] != '\n') {
        if (size == capacity - 1)
            --size;
        text[size++] = '\n';
    }
    [[maybe_unused]] auto ignored = write(STDERR_FILENO, text, size);
    if (const int fd = mirror(); fd >= 0) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        char stamp[32];
        const int length = std::snprintf(stamp, sizeof(stamp), "[%lld.%03ld] ", static_cast<long long>(now.tv_sec),
                                         now.tv_nsec / 1'000'000);
        const iovec parts[] = {{stamp, size_t(length)}, {text, size}};
        ignored = writev(fd, parts, 2);
    }
}

} // namespace muxlessLog
