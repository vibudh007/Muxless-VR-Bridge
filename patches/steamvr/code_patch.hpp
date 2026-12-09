#pragma once
// Writing into this process's own mapped code or read-only data, shared by
// every repair that edits a running SteamVR process. Uses only the C library,
// so the vrserver driver can include it.
//
// Pages never lose a permission while being written. Other threads may be
// running code that shares the page, so the write adds PROT_WRITE to the
// mapping's current protection, read from /proc/self/maps, and then restores
// it. A system that refuses writable executable memory gets the write through
// /proc/self/mem instead, which changes no protection. A failed write changes
// nothing, and the caller leaves its repair inactive.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace codePatch {

inline uintptr_t pageSize() { return static_cast<uintptr_t>(sysconf(_SC_PAGESIZE)); }

// The protection of the one mapping that holds [first, last), or -1.
inline int protection(uintptr_t first, uintptr_t last) {
    FILE *maps = std::fopen("/proc/self/maps", "re");
    if (!maps) return -1;
    int result = -1;
    char *line = nullptr;
    size_t capacity = 0;
    while (getline(&line, &capacity, maps) > 0) {
        unsigned long start, end;
        char access[4];
        if (std::sscanf(line, "%lx-%lx %4c", &start, &end, access) != 3 || first < start || first >= end) continue;
        if (last <= end)
            result = (access[0] == 'r' ? PROT_READ : 0) | (access[1] == 'w' ? PROT_WRITE : 0) |
                     (access[2] == 'x' ? PROT_EXEC : 0);
        break;
    }
    std::free(line);
    std::fclose(maps);
    return result;
}

// Writes `size` bytes at `at`. An aligned 4- or 8-byte write is one store, so
// code running there executes either the old or the new instruction.
inline bool write(void *at, const void *bytes, size_t size) {
    // One writer at a time, so no write restores a protection another changed.
    static std::mutex serial;
    const std::lock_guard lock(serial);
    const auto address = reinterpret_cast<uintptr_t>(at), page = pageSize();
    const auto first = address & ~(page - 1), last = (address + size + page - 1) & ~(page - 1);
    auto *region = reinterpret_cast<void *>(first);
    const int current = protection(first, last);
    if (current >= 0 && !mprotect(region, last - first, current | PROT_WRITE)) {
        if (size == 4 && address % 4 == 0) {
            uint32_t value;
            std::memcpy(&value, bytes, 4);
            __atomic_store_n(static_cast<uint32_t *>(at), value, __ATOMIC_RELAXED);
        } else if (size == 8 && address % 8 == 0) {
            uint64_t value;
            std::memcpy(&value, bytes, 8);
            __atomic_store_n(static_cast<uint64_t *>(at), value, __ATOMIC_RELAXED);
        } else {
            std::memcpy(at, bytes, size);
        }
        // If this is refused, the pages simply stay writable as well.
        mprotect(region, last - first, current);
        return true;
    }
    const int memory = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
    if (memory < 0) return false;
    const bool written = pwrite(memory, bytes, size, static_cast<off_t>(address)) == static_cast<ssize_t>(size);
    close(memory);
    return written;
}

// A free read-write page within a rel32 call's reach of `near`, for a relay
// stub, or null. It searches below `near` first, nearest first: above an
// executable its heap grows, and a mapping there would stop it.
inline void *nearPage(uintptr_t near) {
    constexpr int noReplace = 0x100000;  // MAP_FIXED_NOREPLACE; older headers lack it.
    constexpr uintptr_t reach = uintptr_t(1) << 30, step = 0x10000;
    constexpr uintptr_t lowest = 0x10000;  // The lowest address user space may map.
    const auto page = pageSize();
    near &= ~(step - 1);
    for (int above = 0; above < 2; ++above)
        for (uintptr_t distance = step; distance < reach; distance += step) {
            if (!above && distance + lowest > near) break;
            const auto hint = above ? near + distance : near - distance;
            void *mapping = mmap(reinterpret_cast<void *>(hint), page, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | noReplace, -1, 0);
            if (mapping == MAP_FAILED) continue;
            if (mapping == reinterpret_cast<void *>(hint)) return mapping;
            munmap(mapping, page);  // A kernel without MAP_FIXED_NOREPLACE treats it as a hint.
            return nullptr;
        }
    return nullptr;
}

}  // namespace codePatch
