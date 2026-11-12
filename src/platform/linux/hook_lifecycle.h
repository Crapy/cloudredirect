#pragma once
#include <cerrno>
#include <cstdint>
#include <sys/mman.h>
#include <unistd.h>

namespace LinuxHookLifecycle {
// Unlike a failed read, ENOMEM from mincore proves a required page is unmapped.
// PROT_NONE still succeeds; permission/unsupported-syscall errors prove nothing.
inline bool HasUnmappedPage(const void* address, size_t length) {
    if (!address || !length) return false;
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return false;
    const auto value = reinterpret_cast<uintptr_t>(address);
    if (length - 1 > UINTPTR_MAX - value) return false;
    const auto end = value + length - 1;
    auto page = value - value % static_cast<uintptr_t>(pageSize);
    for (;;) {
        unsigned char resident = 0;
        if (mincore(reinterpret_cast<void*>(page), static_cast<size_t>(pageSize), &resident) == -1 &&
            errno == ENOMEM) return true;
        if (end - page < static_cast<uintptr_t>(pageSize)) return false;
        page += static_cast<uintptr_t>(pageSize);
    }
}
}
